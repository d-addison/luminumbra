#include "core/IsolationConfig.h"
#include "luminumbra_client/app/BushFoliage.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/FarLodSystem.h"
#include "rendering/GBufferTargets.h"
#include "rendering/Mesh.h"
#include "rendering/RenderPipeline.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/SurfaceWeatherFrame.h"
#include "rendering/passes/GBufferPass.h"
#include "rendering/passes/GlassOitPass.h"
#include "rendering/passes/WaterPass.h"
#include "rendering/passes/WaterfallPass.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_program_probe.h"
#include "world/TerrainPresetLoader.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <gtest/gtest.h>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
std::string Read(std::string_view path) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / path);
    EXPECT_TRUE(input.good()) << path;
    std::ostringstream result;
    result << input.rdbuf();
    return result.str();
}

void Contains(const std::string& source, std::string_view text) {
    EXPECT_NE(source.find(text), std::string::npos) << text;
}

void Before(const std::string& source, std::string_view first, std::string_view second) {
    ASSERT_NE(source.find(first), std::string::npos) << first;
    ASSERT_NE(source.find(second), std::string::npos) << second;
    EXPECT_LT(source.find(first), source.find(second));
}

std::size_t Count(const std::string& source, std::string_view text) {
    std::size_t result = 0;
    for (auto position = source.find(text); position != std::string::npos;
         position = source.find(text, position + text.size())) {
        ++result;
    }
    return result;
}

std::string Body(const std::string& source, std::string_view signature) {
    const auto signature_position = source.find(signature);
    if (signature_position == std::string::npos) {
        return {};
    }
    const auto start = source.find('{', signature_position);
    if (start == std::string::npos) {
        return {};
    }
    int depth = 0;
    for (auto position = start; position < source.size(); ++position) {
        if (source[position] == '{') {
            ++depth;
        } else if (source[position] == '}' && --depth == 0) {
            return source.substr(start, position - start + 1);
        }
    }
    return {};
}

std::string WithoutDiagnosticBlocks(std::string source, std::size_t expected_blocks = 2) {
    // Surface instrumentation is additive too; preserve the original off-byte oracle.
    constexpr std::string_view surface_guard = "#ifdef LUMIN_DIAG_SURFACE\n";
    for (auto start = source.find(surface_guard); start != std::string::npos;
         start = source.find(surface_guard)) {
        const auto end = source.find("#endif\n", start);
        EXPECT_NE(end, std::string::npos);
        if (end == std::string::npos) {
            return {};
        }
        const auto body =
            source.substr(start + surface_guard.size(), end - start - surface_guard.size());
        EXPECT_EQ(body.find("#if"), std::string::npos);
        EXPECT_EQ(body.find("#else"), std::string::npos);
        source.erase(start, end + std::string_view("#endif\n").size() - start);
    }
    constexpr std::string_view directive = "#ifdef LUMIN_DIAG_IDS\n";
    EXPECT_EQ(Count(source, directive), expected_blocks);
    for (std::size_t block = 0; block < expected_blocks; ++block) {
        auto start = source.find(directive);
        if (start == std::string::npos) {
            return {};
        }
        const auto end = source.find("#endif\n", start);
        if (end == std::string::npos) {
            return {};
        }
        const auto length = end + std::string_view("#endif\n").size() - start;
        const auto alternate = source.find("#else\n", start);
        if (alternate < end) {
            const auto original = source.substr(alternate + 6, end - alternate - 6);
            source.replace(start, length, original);
            continue;
        }
        // Identity blocks introduce a separator; the guarded color location is
        // adjacent to the original color declaration and adds no separator.
        const auto color_location = source.find("layout (location = 0)\n", start);
        if (color_location >= end && start >= 2 && source.substr(start - 2, 2) == "\n\n") {
            source.erase(start - 1, length + 1);
        } else {
            source.erase(start, length);
        }
    }
    return source;
}

std::uint64_t SourceHash(const std::string& source) {
    std::uint64_t value = 14695981039346656037ull;
    for (const char character : source) {
        value = (value ^ static_cast<unsigned char>(character)) * 1099511628211ull;
    }
    return value;
}

// Capture-off execution keeps the complete original call sequence and arguments.
// Ignore formatting only, so running the formatter cannot change the baseline.
std::string WithoutWhitespace(std::string source) {
    source.erase(
        std::remove_if(source.begin(),
                       source.end(),
                       [](unsigned char character) { return std::isspace(character) != 0; }),
        source.end());
    return source;
}

std::string WithoutForwardSubmissionDiagnostics(std::string source, std::string_view member) {
    constexpr std::string_view branch = "if (auto* capture = GBufferDiagnosticCapture::Current())";
    const auto setup = source.find("Shader* draw_shader = " + std::string(member) + ".get();");
    const auto attachment = Body(source, branch);
    EXPECT_NE(setup, std::string::npos);
    EXPECT_FALSE(attachment.empty());
    if (setup == std::string::npos || attachment.empty()) {
        return {};
    }
    const auto start = source.rfind('\n', setup) + 1;
    const auto end = source.find(attachment) + attachment.size();
    source.erase(start, end - start);
    const auto submission = Body(source, branch);
    EXPECT_FALSE(submission.empty());
    if (submission.empty()) {
        return {};
    }
    const auto submission_start = source.rfind('\n', source.find(branch)) + 1;
    const auto submission_end = source.find(submission) + submission.size();
    source.erase(submission_start, submission_end - submission_start);
    constexpr std::string_view selected = "draw_shader->";
    const std::string original = std::string(member) + "->";
    for (auto position = source.find(selected); position != std::string::npos;
         position = source.find(selected, position + original.size())) {
        source.replace(position, selected.size(), original);
    }
    return WithoutWhitespace(source);
}

void ForwardSubmissionContract(const std::string& draw,
                               const std::string& fragment,
                               bool encoded = false,
                               std::string_view command = "graphics().draw_fullscreen(") {
    Contains(draw, "std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;");
    Contains(draw, "if (auto* capture = GBufferDiagnosticCapture::Current())");
    const bool adapter = draw.find("bind_program(program)") != std::string::npos;
    if (adapter) {
        Contains(draw, "DiagnosticExtent{extent.width, extent.height}");
        Contains(draw, "program = capture->variant(draw.diagnostic_source, false)->handle()");
        Before(draw, "diagnostic_attachment.emplace(", "bind_program(program)");
    } else {
        Contains(draw,
                 encoded ? "scene.target, {ctx.internal_w(), ctx.internal_h()}"
                         : "DiagnosticExtent{ctx.internal_w(), ctx.internal_h()}");
        Contains(draw, "draw_shader = capture->variant(draw_shader, false)");
    }
    Contains(draw, "capture->write_current({.mesh_path = {},");
    Contains(draw, ".lod = 0");
    Contains(draw, ".ownership = DiagnosticOwnership::Live");
    Contains(draw, ".pass = DiagnosticPass::Forward");
    Contains(draw, ".provenance = DiagnosticProvenance::Mesh");
    if (encoded) {
        EXPECT_LT(draw.find("Rhi::attach_forward("), draw.find("capture->variant("));
        Contains(draw, ".write = Rhi::ParameterWriter(write)");
    } else if (!adapter) {
        EXPECT_LT(draw.find("diagnostic_attachment.emplace("), draw.find("draw_shader->use()"));
    }
    EXPECT_LT(draw.find("capture->write_current("),
              draw.find(encoded ? command : "AttributedGl::Submit"));
    EXPECT_EQ(Count(draw, "capture->write_current("), 1u);
    Contains(fragment,
             "#ifdef LUMIN_DIAG_IDS\nlayout (location = 6) out uvec4 gDiagnosticIds;\n"
             "uniform uvec4 u_diagnosticIds;\n#endif");
    Contains(fragment, "    gDiagnosticIds = u_diagnosticIds;\n#endif");
    EXPECT_EQ(Count(fragment, "gDiagnosticIds ="), 1u);
}

const std::string kGBufferAdapter = "src/luminumbra_client/rendering/rhi/gl/GBufferDraw.cpp";
const std::string kDiagnosticAdapter =
    "src/luminumbra_client/rendering/rhi/gl/DiagnosticTargets.cpp";
const std::string kTargets = "src/luminumbra_client/rendering/GBufferTargets.cpp";
std::string TargetSources() {
    return Read(kTargets) + Read(kDiagnosticAdapter);
}
const std::string kPass = "src/luminumbra_client/rendering/passes/GBufferPass.cpp";
template<typename Submission>
bool SubmitGenerated(Luminumbra::Rendering::DiagnosticDrawTable& table,
                     Submission submission,
                     std::string_view key,
                     Luminumbra::Rendering::DiagnosticId& id) {
    if constexpr (requires { submission.generated_mesh; }) {
        submission.generated_mesh = key;
        return table.submit(submission, id);
    } else {
        return false;
    }
}
} // namespace

TEST(GroundCoverContract, BushesUseLeafSpraysAtEveryDistanceAndNeverTerrainGrassTexturing) {
    // Generated leaf sprays with the trees' leaf texture, at every distance.
    const auto palette = Body(Read("src/luminumbra_client/app/ProcgenPalettes.cpp"),
                              "void BuildProcgenBushPalette(");
    Contains(palette, "Luminumbra::Rendering::GenerateBush(");
    Contains(palette, "rp.share_leaf_texture(base);");
    const auto draw = Read("src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    Contains(draw, "const bool leafCards = isLeaf || isBush;");
    const auto batch = Body(draw, "void GBufferPass::geometry_pass_static_meshes(");
    Contains(batch, "const bool cards = leaf || bush;");
    Contains(batch, "const bool two_sided = texture ? texture->doubleSided : cards;");
    Contains(
        batch,
        "const float wind = texture || mesh->hasWind ? batch.windStrength : (cards ? .85f : 0.f);");
    Contains(batch, "const int alpha = texture ? (texture->alphaTest ? 3 : 0) : (cards ? 2 : 0);");
    Contains(batch, ".wind = wind,");
    Contains(batch, ".alpha_test = alpha,");
    Contains(batch, ".cull = cull_was_enabled && !two_sided,");
    // Without the leaf texture a bush still uses leaf reflectance, not grass material albedo.
    Contains(batch, ".flat = !texture && (bush || (leaf && distant)),");
    Contains(batch, ".leaf_surface = !texture && bush,");
    const auto adapter = Body(Read("src/luminumbra_client/rendering/rhi/gl/GBufferDraw.cpp"),
                              "bool Gl::draw_instances(");
    Contains(adapter, "glUniform1i(loc.alpha, draw.alpha_test);");
    Contains(adapter, "glUniform1f(loc.wind, draw.wind);");
    Contains(adapter, "glUniform1i(loc.has_wind, mesh.wind != 0);");
    Contains(adapter, "glUniform1i(loc.flat, draw.flat);");
    Contains(adapter, "glUniform1i(loc.leaf, draw.leaf_surface);");
    Contains(adapter, "set_cull(draw.cull);");
    const auto frag = Read("res/shaders/g_buffer.frag");
    Contains(frag, "uniform int u_leafSurface = 0;");
    Contains(frag, "if (proceduralLeaf || u_leafSurface == 1) {");
}

// A three-quarter view foreshortens the palette's 0.48 m width to its
// 0.36 m height. Rasterize the real triangles with the analytical leaf
// cutout used by both g_buffer and shadow_map, then compare to an equal-area disc.
TEST(GroundCoverContract, ObliqueBushLeafDoesNotProjectToADisc) {
    const auto normal = glm::normalize(glm::vec3(0, 1, 1.6180339887f));
    const auto quad = Luminumbra::Client::App::BuildBushLeafCard(glm::vec3(0), normal, .24f, .18f);
    constexpr int extent = 120;
    constexpr float scale = 200;
    const auto project = [normal](glm::vec3 p) {
        return glm::vec2(.75f * p.x, p.y * normal.z - p.z * normal.y);
    };
    const glm::vec2 origin = project(quad[0]);
    const glm::vec2 diagonal = project(quad[2]) - origin;
    const auto lower = glm::inverse(glm::mat2(project(quad[1]) - origin, diagonal));
    const auto upper = glm::inverse(glm::mat2(diagonal, project(quad[3]) - origin));
    std::vector<glm::vec2> samples;
    glm::vec2 center(0);
    for (int y = 0; y < extent; ++y) {
        for (int x = 0; x < extent; ++x) {
            const auto p = (glm::vec2(x, y) + .5f - .5f * extent) / scale;
            const auto a = lower * (p - origin);
            const auto b = upper * (p - origin);
            const auto uv = a.x >= 0 ? glm::vec2(a.x + a.y, a.y) : glm::vec2(b.x, b.x + b.y);
            if (glm::any(glm::lessThan(uv, glm::vec2(0))) ||
                glm::any(glm::greaterThan(uv, glm::vec2(1))))
                continue;
            auto leaf = 2.f * uv - 1.f;
            leaf.x *= 1 + .1f * std::sin(uv.y * 22);
            if (glm::dot(leaf, leaf) <= 1) {
                samples.push_back(p);
                center += p;
            }
        }
    }
    const int area = static_cast<int>(samples.size());
    ASSERT_GT(area, 1500);
    center /= static_cast<float>(area);
    const float radius2 = static_cast<float>(area) / (glm::pi<float>() * scale * scale);
    int overlap = 0;
    for (const auto& p : samples) {
        if (glm::dot(p - center, p - center) <= radius2)
            ++overlap;
    }
    const double iou = static_cast<double>(overlap) / (2 * area - overlap);
    RecordProperty("disc_iou", std::to_string(iou));
    EXPECT_LT(iou, .90);
}

TEST(GroundCoverContract, LeafCardsAreFiniteOutwardQuadsForSideAndPolarNormals) {
    const glm::vec3 center(2, -3, 5);
    for (const glm::vec3 normal : {glm::vec3(1, 0, 0),
                                   glm::vec3(0, 1, 0),
                                   glm::vec3(0, -1, 0),
                                   glm::normalize(glm::vec3(1, 2, 3))}) {
        const auto card = Luminumbra::Client::App::BuildBushLeafCard(center, normal, 0.24f, 0.18f);
        const auto base = (card[0] + card[3]) * .5f;
        const auto tip = (card[1] + card[2]) * .5f;
        EXPECT_NEAR(glm::length(tip - base), 0.48f, 1e-5f);
        EXPECT_NEAR(glm::length(card[3] - card[0]), 0.36f, 1e-5f);
        EXPECT_NEAR(glm::length(card[2] - card[1]), 0.126f, 1e-5f);
        EXPECT_LT(glm::length((base + tip) * 0.5f - center), 1e-5f);
        EXPECT_GT(glm::dot(glm::cross(card[1] - card[0], card[2] - card[0]), normal), 0.0f);
        EXPECT_GT(glm::dot(glm::cross(card[2] - card[0], card[3] - card[0]), normal), 0.0f);
        for (const auto& position : card) {
            EXPECT_TRUE(std::isfinite(position.x));
            EXPECT_TRUE(std::isfinite(position.y));
            EXPECT_TRUE(std::isfinite(position.z));
            EXPECT_NEAR(glm::dot(position - center, normal), 0.0f, 1e-5f);
        }
    }
}

TEST(DiagnosticAttribution, DefaultShaderTextIsUnchangedWithoutTheVariant) {
    // Record consumers and the shared flat record index extend the shader contract.
    // The default path projects both poses into unjittered render pixels.
    // Distant cutout leaves are roughened.
    // Moving models bring textures of their own size.
    // Nearby ground includes rotated detail, relief blending and bank wetness.
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(Read("res/shaders/g_buffer.frag"))),
              0xea9c406144a47c59ull);
    // Foliage separates diffuse sky attenuation from direct cloud shadows and emits sway
    // in render pixels.
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(Read("res/shaders/foliage.frag"))),
              0x322c846f0ab4c355ull);
    EXPECT_EQ(SourceHash(Read("res/shaders/skinned_mesh.vert")), 0x7e4c569dd296b74full);
    EXPECT_EQ(SourceHash(Read("res/shaders/shadow_map.vert")), 0x4d547f89a90cfd03ull);
    // Instanced leaves sample the seasonal ramp at the world-space root and carry story inputs.
    EXPECT_EQ(SourceHash(Read("res/shaders/instanced_mesh.vert")), 0x3b803453d4b8a9fdull);
    Contains(Body(TargetSources(), "void CreateGBufferTargets("), "Rhi::create_gbuffer(");
    const auto adapter = Read(kGBufferAdapter);
    const auto create = Body(adapter, "void create_gbuffer(");
    Contains(adapter, "GL_COLOR_ATTACHMENT4");
    // Six colour outputs with authored surface data, five without, plus depth.
    Contains(create, "i < (authored ? 7u : 6u)");
    Contains(create, "fbo.draw_buffers.push_back(image.aspect);");
    EXPECT_EQ(adapter.find("GL_COLOR_ATTACHMENT6"), std::string::npos);
    EXPECT_EQ(create.find("Diagnostic"), std::string::npos);
}

TEST(DiagnosticAttribution, DisabledScopeDoesNotAllocateTargetsOrCompileVariants) {
    const auto producers = TargetSources() + Read(kPass);
    Contains(producers, "static thread_local GBufferDiagnosticCapture* capture = nullptr;");
    const auto constructor = Body(producers, "GBufferDiagnosticCapture::GBufferDiagnosticCapture(");
    Contains(constructor, "SetCurrent(this);");
    EXPECT_EQ(constructor.find("gl"), std::string::npos);
    EXPECT_EQ(constructor.find("ensure("), std::string::npos);
    EXPECT_EQ(constructor.find("make_unique<Shader>"), std::string::npos);
    const auto variant = Body(producers, "Shader* GBufferDiagnosticCapture::variant(");
    Contains(variant, "if (!shader || !shader->IsValid())");
    Contains(variant, "LUMIN_DIAG_IDS 1");
    Contains(variant, "LUMINUMBRA_FAR_WORLD_LADDER 1");
    EXPECT_LT(variant.find("if (!shader"), variant.find("make_unique<Shader>"));
    EXPECT_EQ(Count(producers, "if (capture) {\n        shader = capture->variant("), 3u);
    Contains(Body(producers, "GBufferDiagnosticCapture::~GBufferDiagnosticCapture()"),
             "SetCurrent(nullptr);");
}

TEST(DiagnosticAttribution, BothFragmentWritersUseTheExistingDiscardAndDepth) {
    for (const auto* path : {"res/shaders/g_buffer.frag", "res/shaders/foliage.frag"}) {
        const auto source = Read(path);
        Contains(source,
                 "#ifdef LUMIN_DIAG_IDS\nlayout (location = 6) out uvec4 gDiagnosticIds;\n"
                 "uniform uvec4 u_diagnosticIds;\n#endif");
        Contains(source, "#ifdef LUMIN_DIAG_IDS\n    gDiagnosticIds = u_diagnosticIds;\n#endif");
        const auto main = Body(source, "void main()");
        const auto write = main.find("gDiagnosticIds = u_diagnosticIds;");
        ASSERT_NE(write, std::string::npos);
        ASSERT_NE(main.rfind("discard;"), std::string::npos);
        EXPECT_LT(main.rfind("discard;"), write);
        EXPECT_EQ(main.find("return;"), std::string::npos);
        EXPECT_EQ(Count(main, "gDiagnosticIds ="), 1u);
    }
    const auto source = Read("res/shaders/g_buffer.frag");
    EXPECT_EQ(source.find("gl_FragDepth"), std::string::npos);
    Contains(source, "u_alphaTest == 3 && baseColor.a < 0.5");
}

TEST(DiagnosticAttribution, DeferredVertexSiblingsSelectVariantsAndUploadIntegerIdentities) {
    const auto pass = Read(kPass);
    EXPECT_EQ(Count(pass, "shader = capture->variant("), 3u);
    EXPECT_EQ(Count(pass, "diagnostic_uniforms.Cache(*shader)"), 3u);
    Contains(pass, "? \"instanced_static_mesh_ladder\"");
    Contains(pass, "? \"skinned_mesh_ladder\"");
    const auto instances = Body(pass, "void GBufferPass::geometry_pass_static_meshes(");
    Contains(instances, "std::numeric_limits<std::int32_t>::max()");
    Before(instances, "diagnostic_static_mesh_index_count", "encoder.draw_instances(");
    const auto adapter = Read(kGBufferAdapter);
    Contains(Body(adapter, "bool valid_instances("), "Gl::valid_static_mesh(mesh, batch.indices)");
    Contains(Body(adapter, "bool Gl::valid_static_mesh("), "std::numeric_limits<GLsizei>::max()");
    Before(Body(adapter, "bool Gl::draw_instances("),
           "valid_instances(",
           "glDrawElementsInstancedBaseInstance");
    const auto write =
        Body((TargetSources() + Read(kPass)), "void GBufferDiagnosticCapture::write(");
    Contains(write, "state_->table.submit(submission, id)");
    Contains(write, "const auto program = Rhi::Gl::program_name(shader.handle());");
    Contains(write, "glProgramUniform4uiv(program, entry.identity, 1, id.data())");
    EXPECT_LT(write.find("state_->table.submit"), write.find("glProgramUniform4uiv"));
    Contains(write, "state_->refused = true;");
    Contains(write, "!state_->refused && !state_->table.submit");
    EXPECT_EQ(write.find("throw"), std::string::npos);
    Contains(write, "diagnostic_writer_without_variant");
    EXPECT_EQ(Read(kPass).find("state_->table.submit"), std::string::npos);
    EXPECT_EQ(Read(kPass).find("GBufferDiagnosticCapture::write("), std::string::npos);
}

TEST(DiagnosticAttribution, RefusalNeverThrowsAndEveryPassExitRestoresCallerBindings) {
    const auto source = TargetSources() + Read(kPass);
    const auto unsupported = Body(source, "void GBufferDiagnosticCapture::unsupported(");
    Contains(unsupported, "state_->refused = true;");
    Contains(unsupported, "if (state_->refused)");
    EXPECT_EQ(unsupported.find("throw"), std::string::npos);
    const auto pass = Body(source, "GBufferDrawStats GBufferPass::execute(");
    const auto adapter = Read(kGBufferAdapter);
    const auto save = Body(adapter, "void GBufferCaller::save(");
    Contains(save, "glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao_)");
    Contains(save, "glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_)");
    Contains(save, "glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_)");
    Contains(pass, "ReplayRollback restore_gl([=, this]() noexcept");
    Contains(Body(pass, "ReplayRollback restore_gl("), "previous.restore(m_gbuffer)");
    const auto restore = Body(adapter, "void GBufferCaller::restore(");
    Contains(restore, "glBindVertexArray(static_cast<GLuint>(vao_))");
    Contains(
        restore,
        "original_ && name == original_ ? Resources::name(target.owner, target.target) : name");
    Contains(restore, "glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current(draw_))");
    Contains(restore, "glBindFramebuffer(GL_READ_FRAMEBUFFER, current(read_))");
    Contains(restore, "glEnable(GL_CULL_FACE)");
    Contains(restore, "glDisable(GL_CULL_FACE)");
    Before(pass, "ReplayRollback restore_gl(", ".begin_gbuffer(");
}

TEST(DiagnosticAttribution, InactivePassGuardsAllSnapshotAndRestoreWork) {
    const auto pass = Body(Read(kPass), "GBufferDrawStats GBufferPass::execute(");
    Contains(pass,
             "const bool diagnostic_capture = GBufferDiagnosticCapture::Current() != nullptr;");
    const auto snapshot = Body(pass, "if (diagnostic_capture)");
    Contains(snapshot, "previous.save(m_gbuffer, caller.cull_enabled)");
    EXPECT_EQ(Count(pass, "previous.save("), 1u);
    const auto adapter = Read(kGBufferAdapter);
    const auto save = Body(adapter, "void GBufferCaller::save(");
    EXPECT_EQ(Count(save, "glGetIntegerv("), 3u);
    EXPECT_EQ(Count(save, "glIsEnabled("), 0u);
    EXPECT_EQ(Count(pass, "glGetIntegerv("), 0u);
    EXPECT_EQ(Count(pass, "glIsEnabled("), 0u);
    const auto query = Body(Read(kPass), "GBufferPass::CallerState::QueryExternal()");
    Contains(query, "Rhi::culling_enabled()");
    const auto culling = Body(Read("src/luminumbra_client/rendering/rhi/gl/DrawResources.cpp"),
                              "bool culling_enabled()");
    EXPECT_EQ(Count(culling, "glIsEnabled("), 1u);
    Contains(culling, "glIsEnabled(GL_CULL_FACE)");
    const auto restore = Body(pass, "ReplayRollback restore_gl(");
    Before(restore, "if (diagnostic_capture)", "previous.restore(m_gbuffer)");
    EXPECT_EQ(Count(pass, "previous.restore("), 1u);
    Contains(pass, "if (!diagnostic_capture) {\n        Rhi::finish_gbuffer();\n    }");
    Contains(Body(adapter, "void finish_gbuffer("), "glBindFramebuffer(GL_FRAMEBUFFER, 0)");
}

TEST(DiagnosticAttribution, StaticInstancesSubmitOnceEachWithTheResolvedLod) {
    const auto pass = Body(Read(kPass), "void GBufferPass::geometry_pass_static_meshes(");
    Contains(pass, "batch.drawPath == LodMeshPath(batch.basePath, level)");
    Contains(pass, ".lod = resolved_lod");
    Contains(pass, ".split_ids = capture != nullptr");
    Contains(pass, "Rhi::ParameterWriter(join)");
    Before(pass, "capture->write(", "encoder.draw_instances(");
    Contains(pass, "batch.basePath.size() > 1024 || batch.drawPath.size() > 1024");
    Contains(pass, "static_mesh_identity_path_limit");
    // An unrecordable identity path still draws; only the index-count refusal skips.
    Contains(pass, "!identity_path_unrecordable && level < kStaticPropLodCount");
    EXPECT_EQ(pass.find("capture->unsupported(\"static_mesh_identity_path_limit\")"),
              std::string::npos);
    const auto adapter = Read(kGBufferAdapter);
    const auto instances = WithoutWhitespace(Body(adapter, "bool Gl::draw_instances("));
    Contains(instances, "for(GLuintinstance=0;instance<count;++instance)");
    Before(instances,
           "draw.identity(pipeline.program)",
           "AttributedGl::Submit(glDrawElementsInstancedBaseInstance,");
    Contains(instances, "nullptr,1,instance);");
    Contains(instances, "}else{draw_indexed(batch.indices,count);");
    Contains(Body(adapter, "void draw_indexed("), "AttributedGl::Submit(glDrawElementsInstanced,");
    const auto skinned = Body(Read(kPass), "void GBufferPass::geometry_pass_skinned_meshes(");
    Contains(skinned, ".mesh_path = mesh_info.meshPath");
    Before(skinned, "capture->write(", "encoder.draw_skinned(");
    Contains(skinned, "Rhi::ParameterWriter(identity)");
    const auto draw = Body(Read(kGBufferAdapter), "bool Gl::draw_skinned(");
    Before(draw, "glBindVertexArray(", "draw.identity(");
    Before(draw, "draw.identity(", "submit_ranges(draw.ranges, draw.indices);");
    Contains(Body(Read(kGBufferAdapter), "void submit_ranges("),
             "AttributedGl::Submit(glDrawElements,");
}

TEST(DiagnosticAttribution, BothLegacyFarWritersCarryTheActualTierAndOwner) {
    const auto far = Body(Read("src/luminumbra_client/rendering/FarLodSystem.cpp"),
                          "void FarLodSystem::draw_gbuffer(");
    EXPECT_EQ(Count(far, ".lod = static_cast<std::uint32_t>(region.tier)"), 2u);
    EXPECT_EQ(Count(far, ".ownership = DiagnosticOwnership::LegacyFar"), 2u);
    Contains(far, "legacy_far_terrain");
    Contains(far, "legacy_far_water");
    using namespace Luminumbra::Rendering;
    DiagnosticDrawTable table;
    for (const std::uint32_t lod : {1u, 2u}) {
        DiagnosticId id{};
        ASSERT_TRUE(table.submit({.mesh_path = {},
                                  .shader_variant = "legacy_far_terrain",
                                  .chunk = {},
                                  .lod = lod,
                                  .ownership = DiagnosticOwnership::LegacyFar,
                                  .pass = DiagnosticPass::GBuffer,
                                  .provenance = DiagnosticProvenance::Unsupported},
                                 id));
        EXPECT_EQ(id[2], lod);
        EXPECT_EQ(id[3], 258u);
    }
    EXPECT_FALSE(table.complete_coverage());
}

TEST(DiagnosticAttribution, CapabilityRefusalIsAnExplicitUnsupportedRecord) {
    const auto targets = (TargetSources() + Read(kPass));
    const auto attach = Body(targets, "bool GBufferDiagnosticCapture::attach_target(");
    Contains(attach, "state_->framebuffer != 0 ||");
    Contains(attach, "forward ? !state_->captured : state_->forward_captured");
    Contains(attach, "nested_gbuffer_attachment");
    Contains(attach, "!framebuffer || !position");
    Contains(attach, "max_buffers < 7");
    Contains(attach, "max_buffers > static_cast<GLint>(state_->buffers.size())");
    Contains(attach, "max_attachments < 7");
    Contains(attach, "diagnostic_mrt_capability");
    Contains(attach, "diagnostic_attachment_lease_unavailable");
    Contains(attach, "diagnostic_integer_target_unsupported");
    Contains(attach, "diagnostic_attachment_occupied");
    Contains(attach, "diagnostic_mrt_incomplete");
    Contains(Body(targets, "bool GBufferDiagnosticCapture::attach("), "unsupported(reason)");
    EXPECT_LT(attach.find("attachment_type != GL_NONE"), attach.find("targets.ensure("));
    const auto refusal = Body(targets, "void GBufferDiagnosticCapture::unsupported(");
    Contains(refusal, "state_->failed = true");
    Contains(refusal, ".provenance = DiagnosticProvenance::Unsupported");
    Contains(refusal, "state_->table.submit(");
    Contains(refusal, "state_->refused = true;");
    EXPECT_EQ(refusal.find("throw"), std::string::npos);
    const auto complete = Body(targets, "bool GBufferDiagnosticCapture::complete()");
    Contains(complete, "state_->captured && !state_->framebuffer");
    Contains(complete, "!state_->attachment_lease");
    Contains(complete, "!state_->failed");
    Contains(complete, "!state_->refused");
    Contains(complete, "state_->table.complete_coverage()");
}

TEST(DiagnosticAttribution, ResizeAndIncompleteAttachmentRestoreTheEntireDrawBufferState) {
    const auto targets = (TargetSources() + Read(kPass));
    const auto attach = Body(targets, "bool GBufferDiagnosticCapture::attach_target(");
    Contains(attach, "width <= 0 || height <= 0");
    Contains(attach, "static_cast<std::uint32_t>(width) != extent.width");
    Contains(attach, "static_cast<std::uint32_t>(height) != extent.height");
    Contains(attach, "diagnostic_gbuffer_extent_mismatch");
    Contains(attach, "targets.ensure(true, extent, 7)");
    Contains(attach, "GL_DRAW_BUFFER0 + static_cast<GLenum>(index)");
    Contains(attach, "glGetBooleani_v(GL_COLOR_WRITEMASK, 6, state_->color_mask.data())");
    Contains(attach, "glColorMaski(6, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE)");
    Contains(attach, "if (!complete) {\n        detach_target();");
    EXPECT_LT(attach.find("GL_DRAW_BUFFER0"), attach.find("glFramebufferTexture2D("));
    const auto detach = Body(targets, "void GBufferDiagnosticCapture::detach_target()");
    Contains(detach, "GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0");
    Contains(detach, "glDrawBuffers(state_->buffer_count, state_->buffers.data())");
    Contains(detach, "glColorMaski(6,");
    Contains(detach, "static_cast<GLuint>(saved_framebuffer)");
    const auto retire = Body(targets, "void GBufferDiagnosticCapture::before_destroy(");
    Contains(retire,
             "state_->framebuffer == Rhi::Gl::Resources::name(gbuffer.owner, gbuffer.target)");
    EXPECT_LT(retire.find("detach_target();"), retire.find("gbuffer_recreated_during_capture"));
    const auto destroy = Body(targets, "void DestroyGBufferTargets(");
    Before(destroy, "capture->before_destroy(gbuffer)", "Rhi::destroy_gbuffer(");
    Before(Body(Read(kGBufferAdapter), "void destroy_gbuffer("),
           "registry.release(gbuffer.target)",
           "registry.release(image)");
}

TEST(DiagnosticAttribution, MissingProducerMetadataCannotClaimCompleteCoverage) {
    const auto pass = Read(kPass);
    const auto pipeline = Read("src/luminumbra_client/rendering/RenderPipeline.cpp");
    Contains(pipeline, "terrain_resident_lod_unavailable");
    Contains(pipeline, "terrain_identity_draw_limit");
    Contains(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
             "ladder_backend_identity_unavailable");
    Contains(Read("src/luminumbra_client/rendering/passes/StaticDrawPass.cpp"),
             "authored_static_surface");
    Contains(pass, "tree_impostor_fragment_output_unavailable\", 3");
    Contains(pass, "DiagnosticProvenance::Unsupported");
    const auto targets = (TargetSources() + Read(kPass));
    Contains(targets, "Diagnostic capture scopes cannot nest");
    Contains(targets, "Diagnostic capture requires a fresh draw table");
    Contains(targets, "diagnostic_shader_variant_limit");
    Contains(targets, "diagnostic_shader_variant_unavailable");
    Contains(Body(targets, "void GBufferDiagnosticCapture::unsupported("),
             ".provenance = DiagnosticProvenance::Unsupported");
    Contains(Body(targets, "bool GBufferDiagnosticCapture::complete()"),
             "state_->table.complete_coverage()");
}

TEST(DiagnosticAttribution, DeferredAttachmentScopeEndsBeforeCallerStateRestoration) {
    const auto pass = Read(kPass);
    const auto execute = Body(pass, "GBufferDrawStats GBufferPass::execute(");
    Before(execute,
           "ReplayRollback restore_gl(",
           "GBufferDiagnosticAttachment diagnostic_attachment(");
    Before(execute, ".begin_gbuffer(", "GBufferDiagnosticAttachment diagnostic_attachment(");
    Contains(Body(Read(kGBufferAdapter), "bool Gl::begin_gbuffer("),
             "glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)");
    Before(execute, "GBufferDiagnosticAttachment diagnostic_attachment(", "geometry_pass_chunks(");
    Before(execute,
           "GBufferDiagnosticAttachment diagnostic_attachment(",
           "geometry_pass_skinned_meshes(");
    EXPECT_EQ(pass.find("glFramebufferTexture"), std::string::npos);
    EXPECT_EQ(Read("src/luminumbra_client/rendering/static_preview/StaticRenderer.cpp")
                  .find("GBufferDiagnosticAttachment"),
              std::string::npos);
    // Pin the allocation sequence in the adapter, ignoring formatting.
    EXPECT_EQ(SourceHash(WithoutWhitespace(Body(Read(kGBufferAdapter), "void create_gbuffer("))),
              0x084f63417eabdb66ull);
}

constexpr auto kTerrainAdapter = "src/luminumbra_client/rendering/rhi/gl/TerrainPool.cpp";

TEST(DiagnosticAttribution, TerrainSubmitsOriginalCommandsInBucketOrderWithResidentMetadata) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/RenderPipeline.cpp"),
                           "void RenderPipeline::draw_chunks_mdi(");
    Contains(draw, ".lod = rd.diagnostic_lod");
    Contains(draw, ".mesh_version = rd.mesh_version");
    Contains(draw, ".geometry_generation = a.geometry_generation");
    Contains(draw, "write_cursor[a.block_index]++");
    Contains(draw, "cmd.count = a.index_count");
    Contains(draw, "cmd.instanceCount = 1u");
    Contains(draw, "cmd.firstIndex = a.index_offset");
    Contains(draw, "cmd.baseVertex = a.vertex_offset");
    Contains(draw, "cmd.baseInstance = static_cast<u32>(dst)");
    const auto attributed = Body(Read(kTerrainAdapter), "void SubmitDiagnosticTerrainBucket(");
    const auto identity = Body(Read("src/luminumbra_client/rendering/RenderPipeline.cpp"),
                               "void WriteTerrainIdentity(");
    Contains(attributed, "const auto& resident = draws[draw - first]");
    Contains(identity, "number(resident.chunk[0])");
    Contains(identity, "number(resident.chunk[1])");
    Contains(identity, "number(resident.chunk[2])");
    Contains(identity, "number(resident.mesh_version)");
    Contains(identity, "resident.geometry_generation)");
    Contains(identity, ".mesh_path = {}");
    Contains(identity, "ladder ? \"terrain_mdi_ladder\" : \"terrain_mdi\"");
    Contains(identity, ".chunk = {resident.chunk[0], resident.chunk[1], resident.chunk[2]}");
    Contains(identity, ".lod = static_cast<std::uint32_t>(resident.lod)");
    Contains(identity, ".ownership = DiagnosticOwnership::Live");
    Contains(identity, ".pass = DiagnosticPass::GBuffer");
    Contains(identity, ".provenance = DiagnosticProvenance::Unknown");
    Contains(identity, ".generated_mesh = mesh_key");
    Before(identity, "capture->write_current(", "capture->refused()");
    Before(attributed, "write_identity(capture, resident, ladder)", "glDrawElementsIndirect,");
    Before(identity, "capture->clear_current_identity();", "capture = nullptr;");
    Contains(attributed, "draw * command_stride");
    EXPECT_EQ(Count(attributed, "glDrawElementsIndirect,"), 1u);
    EXPECT_EQ(Count(attributed, "AttributedGl::Submit("), 2u);
    // A full identity table stops per-command draws before the refused command.
    const auto refusal = Body(identity, "if (capture->refused())");
    Before(refusal, "capture->clear_current_identity();", "capture = nullptr;");
    Before(attributed, "write_identity(capture, resident, ladder)", "if (!capture)");
    Before(attributed, "if (!capture)", "break;");
    Before(attributed, "break;", "glDrawElementsIndirect,");
    // One guarded retirement per bucket covers both the per-command and batched draws.
    Before(attributed, "pool.mark_submitted(bucket)", "glDrawElementsIndirect,");
    EXPECT_EQ(Count(attributed, "mark_submitted("), 1u);
    EXPECT_EQ(Count(attributed, "retirement.submitted = true;"), 2u);
    Before(attributed, "glDrawElementsIndirect,", "retirement.submitted = true;");
    Contains(draw, ".write_identity = WriteTerrainIdentity");
    Contains(Body(Read(kTerrainAdapter), "void TerrainStream::submit("),
             "SubmitDiagnosticTerrainBucket(");
    const auto chunks = Body(Read(kPass), "void GBufferPass::geometry_pass_chunks(");
    Contains(chunks, "input.submit_terrain_chunks(frustum_planes)");
    EXPECT_EQ(chunks.find("live_terrain_mdi_unsupported"), std::string::npos);
    Contains(chunks, "stats.terrain_draws += ts.draws");
    Contains(chunks, "stats.terrain_indices += ts.indices");
}

TEST(DiagnosticAttribution, TerrainCaptureStagesOnlyAttachedDeferredDrawsAndBoundsAllocation) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/RenderPipeline.cpp"),
                           "void RenderPipeline::draw_chunks_mdi(");
    const auto empty = Body(draw, "if (visible_chunks.empty() || block_count == 0)");
    Contains(empty, "return;");
    const auto no_draws = Body(draw, "if (running == 0)");
    Contains(no_draws, "return;");
    Before(draw, "if (running == 0)", "GBufferDiagnosticCapture::Current()");
    const auto unattached =
        Body(draw, "if (diagnostic_capture && !diagnostic_capture->deferred_attached())");
    Contains(unattached, "diagnostic_capture = nullptr");
    Contains(draw, "std::unique_ptr<DiagnosticTerrainDraw[]> diagnostic_chunks;");
    Before(
        draw, "diagnostic_capture = nullptr", "std::make_unique<DiagnosticTerrainDraw[]>(running)");
    Before(draw,
           "if (diagnostic_capture && running > 65536)",
           "std::make_unique<DiagnosticTerrainDraw[]>(running)");
    // An excessive draw count ends coverage without aborting the frame.
    const auto excess = Body(draw, "if (diagnostic_capture && running > 65536)");
    Before(excess, "unsupported(\"terrain_identity_draw_limit\")", "diagnostic_capture = nullptr;");
    EXPECT_EQ(excess.find("throw"), std::string::npos);
    EXPECT_EQ(Count(draw, "std::make_unique<DiagnosticTerrainDraw[]>(running)"), 1u);
    Contains(draw, "if (diagnostic_capture) {\n            diagnostic_chunks[dst] =");
    // Only the diagnostic branch expands a bucket into individual commands.
    const auto submit = Body(Read(kTerrainAdapter), "void TerrainStream::submit(");
    const auto staged = Body(submit, "if (!diagnostic_chunks.empty())");
    Contains(staged, "SubmitDiagnosticTerrainBucket(");
    Contains(staged, "diagnostic_chunks.subspan(first, count)");
    Contains(draw, ".diagnostics = {diagnostic_chunks.get(), diagnostic_chunks ? running : 0}");
    Contains(submit,
             "} else {\n            Luminumbra::Rendering::AttributedGl::Submit(\n"
             "                glMultiDrawElementsIndirect,");
    Contains(submit, "first * sizeof(Command)");
    Contains(submit, "static_cast<GLsizei>(count)");
    const auto attributed = Body(Read(kTerrainAdapter), "void SubmitDiagnosticTerrainBucket(");
    Contains(attributed, "++draw, mdi_first = draw)");
    Contains(attributed, "mdi_first * command_stride");
    Contains(attributed, "static_cast<GLsizei>(first + count - mdi_first)");
    Contains(submit, "static_cast<GLsizei>(sizeof(Command))");
    EXPECT_EQ(Count(submit, "glMultiDrawElementsIndirect,"), 1u);
    EXPECT_EQ(Count(draw + submit, "write_current("), 0u);
    EXPECT_EQ((draw + submit).find("glGet"), std::string::npos);
    EXPECT_EQ((draw + submit).find("glProgramUniform"), std::string::npos);
}

TEST(DiagnosticAttribution, TerrainSnapshotsLodInsideVersionValidationAndCommitsAfterUpload) {
    const auto storage_header = Read("src/luminumbra_client/rendering/rhi/SceneStorage.h");
    Contains(Body(storage_header, "struct ChunkRenderData"), "int diagnostic_lod = -1;");
    Contains(Body(storage_header, "struct ChunkMeshPayload"), "int diagnostic_lod = -1;");
    const auto pipeline = Read("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto copy = Body(pipeline, "bool RenderPipeline::copy_terrain_mesh_payload(");
    Before(copy, "if (version_before != chunk.mesh_version)", "payload.diagnostic_lod =");
    Contains(copy, "payload.diagnostic_lod = chunk.source_chunk->current_lod.load(");
    Before(copy, "payload.diagnostic_lod =", "const u32 version_after");
    Contains(copy, "if (version_after != version_before ||");
    const auto invalid = Body(copy, "if (version_after != version_before ||");
    Contains(invalid, "payload.vertices.clear()");
    Contains(invalid, "payload.indices.clear()");
    Contains(invalid, "return false;");
    const auto upload = Body(Read("src/luminumbra_client/rendering/rhi/gl/SceneStorage.cpp"),
                             "bool SceneStorage::upload_chunk_mesh(");
    const auto failed = Body(upload, "if (new_handle == ChunkRenderData::kInvalidPoolHandle)");
    Contains(failed, "return false;");
    EXPECT_EQ(failed.find("diagnostic_lod"), std::string::npos);
    Before(upload,
           "if (new_handle == ChunkRenderData::kInvalidPoolHandle)",
           "render_data.diagnostic_lod = payload.diagnostic_lod");
    // The shadow terrain revision bump may sit between these commits; only their order matters.
    Before(upload,
           "render_data.mesh_version = payload.mesh_version;",
           "render_data.refinement = payload.refinement;");
    Before(upload,
           "render_data.refinement = payload.refinement;",
           "render_data.diagnostic_lod = payload.diagnostic_lod;");
}

TEST(DiagnosticAttribution, TerrainRefusesUnknownAndOutOfRangeResidentLodBeforeSubmission) {
    const auto source = Read("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto draw = Body(source, "void RenderPipeline::draw_chunks_mdi(");
    const auto submit = Body(source, "void WriteTerrainIdentity(");
    // The resident LOD is staged with each command; the bucket submitter checks it.
    Contains(draw, ".lod = rd.diagnostic_lod");
    const auto invalid = Body(submit, "if (resident.lod < 0 || resident.lod > 255)");
    // A refusal ends coverage, clears the bound identity and falls back to ordinary
    // submission instead of throwing.
    Before(invalid,
           "unsupported(\"terrain_resident_lod_unavailable\")",
           "capture->clear_current_identity();");
    Before(invalid, "capture->clear_current_identity();", "capture = nullptr;");
    Before(invalid, "capture = nullptr;", "return;");
    EXPECT_EQ(invalid.find("throw"), std::string::npos);
    Before(submit,
           "if (resident.lod < 0 || resident.lod > 255)",
           "static_cast<std::uint32_t>(resident.lod)");
    Before(submit, "if (resident.lod < 0 || resident.lod > 255)", "capture->write_current(");
    // An unavailable resident LOD must never be replaced with the live chunk's newer LOD.
    EXPECT_EQ(draw.find("current_lod"), std::string::npos);
    EXPECT_EQ(submit.find("current_lod"), std::string::npos);
}

TEST(DiagnosticAttribution, AttachmentStorageIsEnsuredBeforeLeaseAndLeaseBeforeAttachment) {
    const auto state = Body(Read(kDiagnosticAdapter), "struct GBufferDiagnosticCapture::State");
    Contains(state, "DiagnosticTargets::AttachmentLease attachment_lease;");
    const auto attach = Body(TargetSources(), "bool GBufferDiagnosticCapture::attach_target(");
    Before(attach,
           "targets.ensure(true, extent, 7)",
           "state_->attachment_lease = targets.acquire_attachment_lease()");
    Before(attach,
           "state_->attachment_lease = targets.acquire_attachment_lease()",
           "if (!state_->attachment_lease)");
    Before(attach, "if (!state_->attachment_lease)", "glFramebufferTexture2D(");
    Contains(attach, "state_->attachment_lease.texture()");
    Contains(attach, "diagnostic_attachment_lease_unavailable");
    EXPECT_EQ(attach.find("attachment_lease.reset()"), std::string::npos);
}

TEST(DiagnosticAttribution, LeaseProtectsAttachmentThroughRollbackAndCallerRestoration) {
    const auto targets = TargetSources();
    const auto attach = Body(targets, "bool GBufferDiagnosticCapture::attach_target(");
    Before(attach, "targets.ensure(true, extent, 7)", "targets.acquire_attachment_lease()");
    Before(attach, "if (!state_->attachment_lease)", "glFramebufferTexture2D(");
    Before(Body(attach, "if (!complete)"), "detach_target();", "diagnostic_mrt_incomplete");
    const auto detach = Body(targets, "void GBufferDiagnosticCapture::detach_target()");
    Before(detach, "GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0", "attachment_lease.reset()");
    Before(detach,
           "glDrawBuffers(state_->buffer_count, state_->buffers.data())",
           "attachment_lease.reset()");
    Before(detach, "static_cast<GLuint>(saved_framebuffer)", "attachment_lease.reset()");
    // One release for each kind of device.
    EXPECT_EQ(Count(detach, "attachment_lease.reset()"), 1u);
    const auto device = Body(targets, "void GBufferDiagnosticCapture::detach_device()");
    Before(device, "state_->target = {}", "attachment_lease.reset()");
    EXPECT_EQ(Count(device, "attachment_lease.reset()"), 1u);
    EXPECT_EQ(Count(targets, "attachment_lease.reset()"), 2u);
}

TEST(DiagnosticAttribution, RetirementChecksLiveObjectAndAttachmentBeforeRestoringDrawBuffers) {
    const auto detach = Body(TargetSources(), "void GBufferDiagnosticCapture::detach_target()");
    Before(detach,
           "glIsFramebuffer(state_->framebuffer)",
           "glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state_->framebuffer)");
    Before(detach,
           "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME",
           "GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0");
    Contains(detach, "static_cast<GLuint>(object_name) == state_->attachment_lease.texture()");
    const auto live = Body(detach, "if (attached)");
    const auto owned = Body(live, "if (attached)");
    Contains(owned, "glDrawBuffers(state_->buffer_count, state_->buffers.data())");
    EXPECT_EQ(Count(detach, "glDrawBuffers("), 1u);
    const auto retired = Body(detach, "if (!attached)");
    Contains(retired, "state_->failed = true;");
    Contains(retired, "gbuffer_retired_during_capture");
    Before(detach, "glColorMaski(6,", "attachment_lease.reset()");
}

TEST(DiagnosticAttribution, RecreationAndBothDestructorsDetachBeforeRetiringStorage) {
    const auto source = TargetSources();
    Before(Body(source, "void DestroyGBufferTargets("),
           "capture->before_destroy(gbuffer)",
           "Rhi::destroy_gbuffer(");
    Before(Body(source, "void GBufferDiagnosticCapture::before_destroy("),
           "detach_target();",
           "gbuffer_recreated_during_capture");
    Contains(Body(source, "void GBufferDiagnosticCapture::before_destroy("),
             "if (state_->failure.empty())");
    Before(Body(source, "GBufferDiagnosticCapture::~GBufferDiagnosticCapture()"),
           "detach();",
           "SetCurrent(nullptr)");
    const auto scope = Body(source, "GBufferDiagnosticAttachment::~GBufferDiagnosticAttachment()");
    Before(scope, "capture_->detach();", "std::uncaught_exceptions() > exceptions_");
    Contains(scope, "capture_->abort();");
    Before(Body(source, "void GBufferDiagnosticCapture::detach()"),
           "detach_target();",
           "unsupported(reason,");
}

namespace {
using namespace Luminumbra::Rendering;

// Use the existing GLAD entry-point hook pattern to observe the real pass.
// Forward every call to the context and restore each entry before leaving scope.
class PassStateProbe {
public:
    explicit PassStateProbe(GLuint retired_fbo = 0)
        : retired_fbo_(retired_fbo) {
        Active() = this;
        glGetIntegerv = GetInteger;
        glIsEnabled = IsEnabled;
        glBindVertexArray = BindVertexArray;
        glBindFramebuffer = BindFramebuffer;
        glGenFramebuffers = GenFramebuffers;
    }
    ~PassStateProbe() {
        glGetIntegerv = previous_get_integer_;
        glIsEnabled = previous_is_enabled_;
        glBindVertexArray = previous_bind_vao_;
        glBindFramebuffer = previous_bind_fbo_;
        glGenFramebuffers = previous_gen_fbos_;
        Active() = nullptr;
    }
    PassStateProbe(const PassStateProbe&) = delete;
    PassStateProbe& operator=(const PassStateProbe&) = delete;

    unsigned integer_queries = 0, enabled_queries = 0, vao_binds = 0;
    unsigned combined_fbo_binds = 0, draw_fbo_binds = 0, read_fbo_binds = 0;

private:
    static void APIENTRY GenFramebuffers(GLsizei count, GLuint* framebuffers) {
        auto& probe = *Active();
        probe.previous_gen_fbos_(count, framebuffers);
        // Force recreation to use a different name even on drivers that reuse
        // the just-deleted name. All allocations and deletions reach real GL.
        for (GLsizei index = 0; index < count; ++index) {
            if (framebuffers[index] == probe.retired_fbo_ && probe.retired_fbo_ != 0) {
                GLuint replacement = 0;
                probe.previous_gen_fbos_(1, &replacement);
                glDeleteFramebuffers(1, &framebuffers[index]);
                framebuffers[index] = replacement;
            }
        }
    }
    static PassStateProbe*& Active() {
        static PassStateProbe* probe = nullptr;
        return probe;
    }
    static void APIENTRY GetInteger(GLenum name, GLint* value) {
        auto& probe = *Active();
        ++probe.integer_queries;
        probe.previous_get_integer_(name, value);
    }
    static GLboolean APIENTRY IsEnabled(GLenum name) {
        auto& probe = *Active();
        ++probe.enabled_queries;
        return probe.previous_is_enabled_(name);
    }
    static void APIENTRY BindVertexArray(GLuint vao) {
        auto& probe = *Active();
        ++probe.vao_binds;
        probe.previous_bind_vao_(vao);
    }
    static void APIENTRY BindFramebuffer(GLenum target, GLuint fbo) {
        auto& probe = *Active();
        if (target == GL_FRAMEBUFFER) {
            ++probe.combined_fbo_binds;
        } else if (target == GL_DRAW_FRAMEBUFFER) {
            ++probe.draw_fbo_binds;
        } else if (target == GL_READ_FRAMEBUFFER) {
            ++probe.read_fbo_binds;
        }
        probe.previous_bind_fbo_(target, fbo);
    }
    decltype(glGetIntegerv) previous_get_integer_ = glGetIntegerv;
    decltype(glIsEnabled) previous_is_enabled_ = glIsEnabled;
    decltype(glBindVertexArray) previous_bind_vao_ = glBindVertexArray;
    decltype(glBindFramebuffer) previous_bind_fbo_ = glBindFramebuffer;
    decltype(glGenFramebuffers) previous_gen_fbos_ = glGenFramebuffers;
    GLuint retired_fbo_ = 0;
};

class AttributionContext {
public:
    AttributionContext() {
        if (glfwInit()) {
            initialized_ = true;
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
            glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
            window_ = glfwCreateWindow(32, 32, "diagnostic attribution", nullptr, nullptr);
            if (window_) {
                glfwMakeContextCurrent(window_);
                ready_ = gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) != 0;
            }
        }
    }
    ~AttributionContext() {
        if (window_) {
            glfwDestroyWindow(window_);
        }
        if (initialized_) {
            glfwTerminate();
        }
    }
    bool ready() const {
        return ready_;
    }

private:
    GLFWwindow* window_ = nullptr;
    bool initialized_ = false;
    bool ready_ = false;
};

TEST(SkinnedMorphGl, BindSpaceDeltasPrecedeJointRotationAndZeroIsBitExact) {
    AttributionContext context;
    ASSERT_TRUE(context.ready());
    MeshPayload payload;
    payload.jointCount = 1;
    payload.indices = {0, 1, 2};
    payload.skinnedVertices.resize(3);
    for (auto& vertex : payload.skinnedVertices) {
        vertex.pos = {1, 0, 0};
        vertex.norm = {0, 0, 1};
        vertex.uv = {0, 0};
        vertex.weights[0] = 255;
    }
    const auto plain = MeshLoader::Adopt(payload);
    ASSERT_TRUE(plain);
    payload.morph.count = 2;
    payload.morphDeltas.resize(6);
    payload.morphDeltas[0].position = {0.25f, 0, 0};
    payload.morphDeltas[0].normal = {1, 0, 0};
    payload.morphDeltas[3].position = {0, 0, -0.5f};
    EXPECT_EQ(payload.upload_bytes(), 3 * sizeof(SkinnedVertex) + 12 + 6 * 24);
    auto coarse = payload;
    coarse.jointSlots = {0};
    coarse.morphDeltas[0].position = {0.75f, 0, 0};
    payload.skinLods.push_back(coarse);
    const auto shaped = MeshLoader::Adopt(payload);
    ASSERT_TRUE(shaped);
    ASSERT_EQ(shaped->skinLods.size(), 1u);
    EXPECT_EQ(payload.upload_bytes(), 2 * coarse.upload_bytes());

    for (const bool shadow : {false, true}) {
        SCOPED_TRACE(shadow);
        auto source =
            Read(shadow ? "res/shaders/shadow_map.vert" : "res/shaders/skinned_mesh.vert");
        if (shadow) {
            const auto firstLine = source.find('\n');
            ASSERT_NE(firstLine, std::string::npos);
            source.insert(firstLine + 1,
                          "#define LUMIN_SHADOW_CASTER\n#define LUMIN_BODY_CASTER\n");
        }
        const auto* text = source.c_str();
        const GLuint program = glCreateProgram();
        const GLuint vertexShader = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vertexShader, 1, &text, nullptr);
        glCompileShader(vertexShader);
        glAttachShader(program, vertexShader);
        glDeleteShader(vertexShader);
        const auto outputs = std::to_array<const char*>(
            {"gl_Position", "VS_OUT.WorldPos", "VS_OUT.WorldNormal", "VS_OUT.Normal"});
        glTransformFeedbackVaryings(program,
                                    shadow ? 1 : static_cast<GLsizei>(outputs.size()),
                                    outputs.data(),
                                    GL_INTERLEAVED_ATTRIBS);
        glLinkProgram(program);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        std::array<char, 1024> log{};
        glGetProgramInfoLog(program, static_cast<GLsizei>(log.size()), nullptr, log.data());
        ASSERT_EQ(linked, GL_TRUE) << log.data();
        glUseProgram(program);
        const glm::mat4 identity(1.0f);
        const auto setIdentity = [&](const char* name) {
            const auto location = glGetUniformLocation(program, name);
            EXPECT_GE(location, 0) << name;
            glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(identity));
        };
        if (shadow) {
            setIdentity("u_model");
            setIdentity("u_lightSpaceMatrix");
        } else {
            setIdentity("model");
            setIdentity("view");
            setIdentity("projection");
        }
        auto joint = identity;
        joint[0] = {0, 1, 0, 0};
        joint[1] = {-1, 0, 0, 0};
        GLuint palette = 0;
        glCreateBuffers(1, &palette);
        glNamedBufferData(palette, sizeof(joint), glm::value_ptr(joint), GL_STATIC_DRAW);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, palette);
        using Feedback = std::array<float, 13>;
        GLuint feedback = 0;
        glCreateBuffers(1, &feedback);
        const auto feedbackBytes =
            static_cast<GLsizeiptr>(shadow ? 4 * sizeof(float) : sizeof(Feedback));
        glNamedBufferData(feedback, feedbackBytes, nullptr, GL_STREAM_READ);
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedback);
        glEnable(GL_RASTERIZER_DISCARD);
        const auto sample = [&](const Mesh& mesh, float jaw, float fold) {
            glBindVertexArray(Rhi::Gl::Resources::mesh_names(mesh.geometry()).vao);
            glUniform4f(glGetUniformLocation(program, "u_morphWeights"), jaw, fold, 0, 0);
            glBeginTransformFeedback(GL_POINTS);
            glDrawArrays(GL_POINTS, 0, 1);
            glEndTransformFeedback();
            Feedback data{};
            glGetNamedBufferSubData(feedback, 0, feedbackBytes, data.data());
            return data;
        };
        const auto base = sample(*plain, 0, 0);
        const auto full = sample(*shaped, 1, 0);
        const auto zero = sample(*shaped, 0, 0);
        EXPECT_EQ(std::memcmp(base.data(), zero.data(), sizeof(base)), 0);
        EXPECT_FLOAT_EQ(base[1], 1.0f);
        EXPECT_FLOAT_EQ(sample(*shaped, 0, 1)[2], -0.5f);
        EXPECT_FLOAT_EQ(full[0], 0.0f);
        EXPECT_FLOAT_EQ(full[1], 1.25f);
        EXPECT_FLOAT_EQ(sample(*shaped->skinLods.front(), 1, 0)[1], 1.75f);
        if (!shadow) {
            EXPECT_FLOAT_EQ(base[5], 1.0f);
            EXPECT_FLOAT_EQ(base[9], 1.0f);
            EXPECT_FLOAT_EQ(full[5] - base[5], 0.25f);
            EXPECT_NEAR(full[8], std::sqrt(0.5f), 1e-6f);
            EXPECT_NEAR(full[9], std::sqrt(0.5f), 1e-6f);
            EXPECT_NEAR(full[11], std::sqrt(0.5f), 1e-6f);
            EXPECT_FLOAT_EQ(sample(*shaped, 0, 1)[6], -0.5f);
        }
        glDisable(GL_RASTERIZER_DISCARD);
        glBindVertexArray(0);
        glUseProgram(0);
        glDeleteBuffers(1, &feedback);
        glDeleteBuffers(1, &palette);
        glDeleteProgram(program);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

class DiagnosticAttributionGl : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(gl_.ready());
        const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
        pass_.init_geometry_shader(root);
        pass_.init_instanced_static_mesh(root);
        pass_.init_skinned_mesh(root);
        pass_.init_gbuffer(resources_, 32, 32);
        ASSERT_TRUE(pass_.geometry_shader()->IsValid());
        ASSERT_TRUE(pass_.instanced_static_mesh_shader()->IsValid());
        ASSERT_TRUE(pass_.skinned_mesh_shader()->IsValid());
        ASSERT_TRUE(targets_.ensure(true, {32, 32}, 7));
        ctx_.camera = &camera_;
        ctx_.screen_width = 32;
        ctx_.screen_height = 32;
        ctx_.isolation = &isolation_;
        ctx_.frustum_planes = planes_;
        ctx_.registry = &resources_;
        input_.root_path = root;
        input_.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            return TerrainSubmitStats{};
        };
        input_.static_model_tex = [](const std::string&) -> const StaticModelTex* {
            return nullptr;
        };
        glGenVertexArrays(1, &entry_vao_);
        glGenFramebuffers(2, entry_fbos_.data());
    }
    void TearDown() override {
        if (gl_.ready()) {
            pass_.destroy_instanced_static_mesh();
            pass_.destroy_skinned_mesh();
            pass_.destroy_gbuffer(resources_);
            glBindVertexArray(0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteVertexArrays(1, &entry_vao_);
            glDeleteFramebuffers(2, entry_fbos_.data());
        }
    }
    static DiagnosticSubmission Submission() {
        return {.mesh_path = "test/diagnostic_leaf",
                .shader_variant = "instanced_static_mesh",
                .chunk = {},
                .lod = 0,
                .ownership = DiagnosticOwnership::Live,
                .pass = DiagnosticPass::GBuffer,
                .provenance = DiagnosticProvenance::Mesh};
    }
    void FillRegistry(std::uint32_t first_draw = 1) {
        DiagnosticId id{};
        // Exercise the production registry's exact 65,536-entry bound.
        for (std::uint32_t draw = first_draw; draw <= 65536; ++draw) {
            ASSERT_TRUE(table_.submit(Submission(), id));
            ASSERT_EQ(id[0], draw);
        }
        ASSERT_TRUE(table_.complete_coverage());
    }
    Mesh* AddMesh(const std::string& path = "test/diagnostic_leaf",
                  const glm::vec3& position = glm::vec3(0.0f)) {
        auto mesh = MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                  {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                  {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                 {0, 1, 2});
        auto* result = mesh.get();
        pass_.register_cached_mesh(path, std::move(mesh));
        const auto entity = entities_.create();
        entities_.emplace<Luminumbra::Components::TransformComponent>(entity).position = position;
        entities_.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = path;
        return result;
    }
    void SetEntryState(bool cull) const {
        glBindVertexArray(entry_vao_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, entry_fbos_[0]);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, entry_fbos_[1]);
        if (cull) {
            glEnable(GL_CULL_FACE);
        } else {
            glDisable(GL_CULL_FACE);
        }
    }
    void ExpectEntryState(bool cull) const {
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), cull ? GL_TRUE : GL_FALSE);
        GLint current = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &current);
        EXPECT_EQ(static_cast<GLuint>(current), entry_vao_);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &current);
        EXPECT_EQ(static_cast<GLuint>(current), entry_fbos_[0]);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &current);
        EXPECT_EQ(static_cast<GLuint>(current), entry_fbos_[1]);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    void ExpectInvalidMetadata(bool excessive_path);
    void ExpectTerrainBuckets(int refused_lod, bool table_full = false);
    // Context is destroyed last, after cached meshes and shaders release their GL objects.
    AttributionContext gl_;
    RenderResourceRegistry resources_;
    GBufferPass pass_;
    DiagnosticTargets targets_;
    DiagnosticDrawTable table_;
    Camera camera_;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation_;
    glm::vec4 planes_[6]{
        {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}};
    RenderContext ctx_;
    GBufferPassInput input_;
    entt::registry entities_;
    GLuint entry_vao_ = 0;
    std::array<GLuint, 2> entry_fbos_{};
};

// Two independent pool blocks exercise bucket changes without filling a large
// block merely to force growth. Each has two resident allocations; commands and
// origins share one buffer just as in RenderPipeline.
class TerrainBucketGeometry {
    struct Command {
        GLuint count, instance_count, first_index, base_vertex, base_instance;
    };
    static_assert(sizeof(Command) == 5 * sizeof(GLuint));

public:
    ~TerrainBucketGeometry() {
        glBindVertexArray(0);
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        glDeleteBuffers(2, buffers_.data());
        for (auto& pool : pools) {
            pool.destroy();
        }
    }
    TerrainBucketGeometry() = default;
    TerrainBucketGeometry(const TerrainBucketGeometry&) = delete;
    TerrainBucketGeometry& operator=(const TerrainBucketGeometry&) = delete;
    bool initialize() {
        stride = sizeof(Command);
        // Slot zero is deliberately unused; command offsets must remain absolute.
        std::array<Command, 5> commands{};
        const std::array<GLuint, 4> origin_slots{3, 1, 4, 2};
        std::array<glm::vec4, 5> origins{};
        const std::array<Luminumbra::VoxelVertex, 3> vertices{{{{-0.2f, -0.6f, 0.5f}, {0, 0, 1}, 1},
                                                               {{0.2f, -0.6f, 0.5f}, {0, 0, 1}, 1},
                                                               {{0.0f, 0.6f, 0.5f}, {0, 0, 1}, 1}}};
        const std::array<Luminumbra::u32, 3> indices{0, 1, 2};
        for (std::size_t draw = 0; draw < 4; ++draw) {
            auto& pool = pools[draw / 2];
            const auto handle = pool.allocate(vertices.data(), 3, indices.data(), 3, "terrain");
            if (handle == ChunkGeometryPool::kInvalid) {
                return false;
            }
            if (draw == 0) {
                first_handle = handle;
            }
            generations[draw] = pool.allocation(handle).geometry_generation;
            const auto& allocation = pool.allocation(handle);
            commands[draw + 1] = {allocation.index_count,
                                  1,
                                  allocation.index_offset,
                                  allocation.vertex_offset,
                                  origin_slots[draw]};
            origins[origin_slots[draw]] = {static_cast<float>(draw) * 0.5f - 0.75f, 0, 0, 0};
        }
        glGenBuffers(2, buffers_.data());
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buffers_[0]);
        glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(commands), commands.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, buffers_[1]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(origins), origins.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        return true;
    }
    void bind(std::size_t bucket) const {
        glBindVertexArray(
            Rhi::Gl::Resources::terrain_names(pools[bucket], pools[bucket].blocks()[0].geometry)
                .vao);
        glBindVertexBuffer(1, buffers_[1], 0, sizeof(glm::vec4));
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buffers_[0]);
    }
    void rewrite_first(Luminumbra::u32 handle) const {
        const auto& allocation = pools[0].allocation(handle);
        const Command command{
            allocation.index_count, 1, allocation.index_offset, allocation.vertex_offset, 3};
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buffers_[0]);
        glBufferSubData(GL_DRAW_INDIRECT_BUFFER, sizeof(Command), sizeof(command), &command);
    }
    std::array<ChunkGeometryPool, 2> pools;
    std::array<std::uint64_t, 4> generations{};
    Luminumbra::u32 first_handle = ChunkGeometryPool::kInvalid;
    std::size_t stride = 0;

private:
    std::array<GLuint, 2> buffers_{};
};

void DiagnosticAttributionGl::ExpectTerrainBuckets(int refused_lod, bool table_full) {
    TerrainBucketGeometry geometry;
    ASSERT_TRUE(geometry.initialize());
    const std::array<DiagnosticTerrainDraw, 4> original{
        {{.chunk = {7, -2, 3}, .lod = 0, .mesh_version = 31},
         {.chunk = {-4, 1, 5}, .lod = 255, .mesh_version = 17},
         {.chunk = {2, 0, -8}, .lod = 2, .mesh_version = 9},
         {.chunk = {1, 3, 6}, .lod = 4, .mesh_version = 23}}};
    auto resident = original;
    for (std::size_t draw = 0; draw < resident.size(); ++draw) {
        resident[draw].geometry_generation = geometry.generations[draw];
    }
    for (const bool ladder : {false, true}) {
        table_.clear();
        auto draws = resident;
        const bool lod_refusal = refused_lod < 0 || refused_lod > 255;
        const bool refusal = lod_refusal || table_full;
        if (lod_refusal) {
            draws[1].lod = refused_lod;
        }
        GBufferDiagnosticCapture capture(targets_, table_);
        if (table_full) {
            // The first terrain command finds the identity table already full.
            ASSERT_NO_FATAL_FAILURE(FillRegistry());
        }
        const auto initial = table_.json();
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        auto* shader = capture.variant(pass_.geometry_shader().get(), ladder);
        ASSERT_NE(shader, nullptr);
        ASSERT_NE(shader, pass_.geometry_shader().get());
        ASSERT_TRUE(shader->IsValid());
        shader->use();
        shader->setMat4("view", glm::mat4(1));
        shader->setMat4("projection", glm::mat4(1));
        shader->setMat3("u_normalViewMatrix", glm::mat3(1));
        shader->setInt("u_useInstanceOrigin", 1);
        shader->setInt("u_forceFlat", 1);
        shader->setInt("u_materialLUT", 0);
        shader->setInt("u_terrainTextures", 1);
        shader->setInt("u_terrainNormals", 2);
        shader->setInt("u_terrainRoughness", 3);
        shader->setInt("u_skinnedTextures", 4);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(pass_.gbuffer()));
        glViewport(0, 0, 32, 32);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CLIP_DISTANCE0);
        glClear(GL_COLOR_BUFFER_BIT);
        auto* active = &capture;
        // An empty bucket consumes no commands, records or retirement state.
        geometry.bind(0);
        const bool was_submitted = geometry.pools[0].blocks()[0].submitted;
        Rhi::SubmitDiagnosticTerrainBucket(
            active, {}, 1, geometry.stride, ladder, geometry.pools[0], 0, WriteTerrainIdentity);
        EXPECT_EQ(geometry.pools[0].blocks()[0].submitted, was_submitted);
        EXPECT_EQ(table_.json(), initial);
        for (std::size_t bucket = 0; bucket < 2; ++bucket) {
            geometry.bind(bucket);
            Rhi::SubmitDiagnosticTerrainBucket(
                active,
                std::span<const DiagnosticTerrainDraw>(draws).subspan(bucket * 2, 2),
                bucket * 2 + 1,
                geometry.stride,
                ladder,
                geometry.pools[bucket],
                0,
                WriteTerrainIdentity);
            EXPECT_TRUE(geometry.pools[bucket].blocks()[0].submitted);
        }
        EXPECT_EQ(active == nullptr, refusal);
        // The position plane proves fallback geometry actually rasterized. Zero
        // IDs alone could otherwise pass if a command was accidentally dropped.
        std::array<DiagnosticId, 32 * 32> ids{};
        std::array<std::array<float, 3>, 32 * 32> positions{};
        glReadBuffer(GL_COLOR_ATTACHMENT6);
        glReadPixels(0, 0, 32, 32, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids.data());
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, 32, 32, GL_RGB, GL_FLOAT, positions.data());
        const auto document = nlohmann::json::parse(table_.json());
        std::array<unsigned, 4> covered{};
        for (std::size_t pixel = 0; pixel < ids.size(); ++pixel) {
            if (positions[pixel][2] != 0.5f) {
                EXPECT_EQ(ids[pixel], DiagnosticId{});
                continue;
            }
            const auto draw = (pixel % 32) / 8;
            ++covered[draw];
            if (table_full || (refusal && draw != 0)) {
                EXPECT_EQ(ids[pixel], DiagnosticId{});
                continue;
            }
            const auto* resolved = table_.resolve(static_cast<std::uint32_t>(draw + 1));
            ASSERT_NE(resolved, nullptr);
            EXPECT_EQ(ids[pixel], *resolved);
            EXPECT_EQ(ids[pixel][0], draw + 1);
            EXPECT_EQ(ids[pixel][2], static_cast<std::uint32_t>(original[draw].lod));
            EXPECT_EQ(document["draws"][draw]["chunk"], original[draw].chunk);
            EXPECT_EQ(document["draws"][draw]["lod"], original[draw].lod);
            EXPECT_EQ(document["draws"][draw]["shader_variant"],
                      ladder ? "terrain_mdi_ladder" : "terrain_mdi");
            const auto& chunk = original[draw].chunk;
            const auto key = "terrain/" + std::to_string(chunk[0]) + "/" +
                             std::to_string(chunk[1]) + "/" + std::to_string(chunk[2]) +
                             "/version/" + std::to_string(original[draw].mesh_version) +
                             "/generation/" + std::to_string(resident[draw].geometry_generation);
            EXPECT_EQ(document["meshes"][ids[pixel][1] - 1]["generated"], key);
        }
        for (const auto pixels : covered) {
            EXPECT_GT(pixels, 0u);
        }
        capture.detach();
        EXPECT_EQ(capture.complete(), !refusal);
        EXPECT_EQ(capture.attachment_failed(), refusal);
        EXPECT_EQ(capture.refused(), table_full);
        EXPECT_EQ(table_.complete_coverage(), !lod_refusal);
        if (table_full) {
            EXPECT_EQ(table_.json(), initial);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST_F(DiagnosticAttributionGl, TerrainIndirectIdentitiesFollowPoolBucketOrder) {
    ExpectTerrainBuckets(0);
}

TEST_F(DiagnosticAttributionGl, TerrainGeometryIdentityTracksUploadsAcrossEvictionAndRedraw) {
    TerrainBucketGeometry geometry;
    ASSERT_TRUE(geometry.initialize());
    auto& pool = geometry.pools[0];
    auto handle = geometry.first_handle;
    std::array<Luminumbra::VoxelVertex, 3> vertices{{{{-0.2f, -0.6f, 0.5f}, {0, 0, 1}, 1},
                                                     {{0.2f, -0.6f, 0.5f}, {0, 0, 1}, 1},
                                                     {{0.0f, 0.6f, 0.5f}, {0, 0, 1}, 1}}};
    const std::array<Luminumbra::u32, 3> indices{0, 1, 2};
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(pass_.geometry_shader().get(), false);
    ASSERT_NE(shader, nullptr);
    ASSERT_NE(shader, pass_.geometry_shader().get());
    ASSERT_TRUE(shader->IsValid());
    shader->use();
    shader->setMat4("view", glm::mat4(1));
    shader->setMat4("projection", glm::mat4(1));
    shader->setMat3("u_normalViewMatrix", glm::mat3(1));
    shader->setInt("u_useInstanceOrigin", 1);
    shader->setInt("u_forceFlat", 1);
    shader->setInt("u_materialLUT", 0);
    shader->setInt("u_terrainTextures", 1);
    shader->setInt("u_terrainNormals", 2);
    shader->setInt("u_terrainRoughness", 3);
    shader->setInt("u_skinnedTextures", 4);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(pass_.gbuffer()));
    glViewport(0, 0, 32, 32);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    auto* active = &capture;
    std::string previous_key;
    // One capture spans initial residency, eviction/recreation, staged update,
    // world clear and final pool destruction/recreation. Every mesh version repeats.
    for (unsigned operation = 0; operation < 5; ++operation) {
        SCOPED_TRACE(operation);
        if (operation != 0) {
            vertices[0].position.x -= 0.01f;
            if (operation == 2) {
                handle = pool.update(handle, vertices.data(), 3, indices.data(), 3, "terrain");
            } else {
                if (operation == 1) {
                    pool.free(handle);
                } else if (operation == 3) {
                    pool.clear();
                } else {
                    pool.destroy();
                }
                handle = pool.allocate(vertices.data(), 3, indices.data(), 3, "terrain");
            }
            ASSERT_NE(handle, ChunkGeometryPool::kInvalid);
            geometry.rewrite_first(handle);
        }
        const auto generation = pool.allocation(handle).geometry_generation;
        ASSERT_NE(generation, 0u);
        // A refused upload must preserve the resident's diagnostic identity too.
        EXPECT_EQ(pool.update(handle, nullptr, 3, indices.data(), 3, "terrain"),
                  ChunkGeometryPool::kInvalid);
        EXPECT_EQ(pool.allocation(handle).geometry_generation, generation);
        const std::array<DiagnosticTerrainDraw, 1> draw{{{.chunk = {7, -2, 3},
                                                          .lod = 0,
                                                          .mesh_version = 31,
                                                          .geometry_generation = generation}}};
        for (unsigned repeat = 0; repeat < 2; ++repeat) {
            geometry.bind(0);
            Rhi::SubmitDiagnosticTerrainBucket(
                active, draw, 1, geometry.stride, false, pool, 0, WriteTerrainIdentity);
            ASSERT_NE(active, nullptr);
        }
        const auto document = nlohmann::json::parse(table_.json());
        ASSERT_EQ(document["draws"].size(), (operation + 1) * 2);
        ASSERT_EQ(document["meshes"].size(), operation + 1);
        const auto first = document["draws"][operation * 2]["mesh"];
        const auto repeated = document["draws"][operation * 2 + 1]["mesh"];
        EXPECT_EQ(first, repeated);
        const auto key = document["meshes"][operation]["generated"].get<std::string>();
        EXPECT_EQ(key, "terrain/7/-2/3/version/31/generation/" + std::to_string(generation));
        EXPECT_NE(key, previous_key);
        previous_key = key;
    }
    capture.detach();
    EXPECT_TRUE(capture.complete());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(DiagnosticAttributionGl, TerrainRefusedLodClearsIdentityForRemainingBuckets) {
    for (const int lod :
         {-1, 256, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()}) {
        SCOPED_TRACE(lod);
        ASSERT_NO_FATAL_FAILURE(ExpectTerrainBuckets(lod));
    }
}

TEST_F(DiagnosticAttributionGl, TerrainTableFullRefusalBatchesEveryRemainingCommand) {
    // A refused identity write ends per-command terrain submission: the capture
    // is dropped for later buckets and every command still rasterizes without IDs.
    ExpectTerrainBuckets(0, true);
}

TEST_F(DiagnosticAttributionGl, LadderFarDrawsDoNotInheritTheLastLiveTerrainIdentity) {
    ctx_.far_world_ladder = true;
    const auto current_identity = [] {
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        DiagnosticId id{};
        const auto location = glGetUniformLocation(static_cast<GLuint>(program), "u_diagnosticIds");
        if (program != 0 && location >= 0) {
            glGetUniformuiv(static_cast<GLuint>(program), location, id.data());
        }
        return id;
    };
    DiagnosticId live{};
    std::vector<DiagnosticId> ladder_ids;
    auto input = input_;
    input.far_selection.effective = FarWorldMode::Ladder;
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        // The last live chunk leaves its identity on the shared terrain program.
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            capture->write_current(Submission());
        }
        live = current_identity();
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [&](const FarWorldPrepareDraw& prepare) {
        FarWorldSubmitStats stats;
        for (int tile = 0; tile < 2; ++tile) {
            FarWorldDrawCommand command;
            command.index_count = 3;
            command.diagnostic_identity.key = {.tier = 1, .tx = tile, .tz = 0};
            command.diagnostic_span = {-32, 64};
            if (prepare(command)) {
                {
                    PassStateProbe probe;
                    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(command.index_count));
                    EXPECT_EQ(probe.integer_queries, 0u);
                }
                ladder_ids.push_back(current_identity());
                ++stats.draws;
            }
        }
        // Missing resident metadata refuses at the backend before a draw occurs.
        FarWorldDrawCommand missing;
        missing.index_count = 3;
        if (prepare(missing)) {
            EXPECT_FALSE(FarWorldDiagnosticDraw::Write(missing.index_count));
            ++stats.refused;
        }
        return stats;
    };
    table_.clear();
    GBufferDiagnosticCapture capture(targets_, table_);
    SetEntryState(false);
    EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input));
    EXPECT_NE(live, DiagnosticId{});
    ASSERT_EQ(ladder_ids.size(), 2u);
    for (const auto& id : ladder_ids) {
        EXPECT_NE(id, DiagnosticId{});
        EXPECT_NE(id, live);
    }
    EXPECT_NE(ladder_ids.front(), ladder_ids.back());
    EXPECT_FALSE(capture.complete());
    Contains(table_.json(), "ladder_backend_identity_unavailable");
    ExpectEntryState(false);
    EXPECT_TRUE(targets_.reset());
}

TEST_F(DiagnosticAttributionGl, ClearIdentityOnlyChangesTheBoundCaptureVariant) {
    GBufferDiagnosticCapture capture(targets_, table_);
    capture.clear_current_identity(); // Unattached is also a no-op.
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(pass_.geometry_shader().get(), false);
    ASSERT_NE(shader, nullptr);
    ASSERT_NE(shader, pass_.geometry_shader().get());
    shader->use();
    capture.write_current(Submission());
    const auto program = RenderProbe::Program(shader->handle());
    const auto location = glGetUniformLocation(program, "u_diagnosticIds");
    ASSERT_GE(location, 0);
    DiagnosticId before{};
    glGetUniformuiv(program, location, before.data());
    ASSERT_NE(before, DiagnosticId{});
    pass_.geometry_shader()->use();
    capture.clear_current_identity();
    glUseProgram(0);
    capture.clear_current_identity();
    DiagnosticId after{};
    glGetUniformuiv(program, location, after.data());
    EXPECT_EQ(after, before);
    shader->use();
    capture.clear_current_identity();
    glGetUniformuiv(program, location, after.data());
    EXPECT_EQ(after, DiagnosticId{});
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(DiagnosticAttributionGl, LadderSubmissionRefusalsOutsideDrawIndexedInvalidateCapture) {
    input_.far_selection.effective = FarWorldMode::Ladder;
    ctx_.far_world_ladder = true;
    // Initial error, VAO binding, and VAO restoration can all refuse outside
    // DrawIndexed. The submission result must invalidate even an empty table.
    for (unsigned failure = 0; failure < 4; ++failure) {
        SCOPED_TRACE(failure);
        table_.clear();
        input_.submit_ladder = [failure](const FarWorldPrepareDraw& prepare) {
            FarWorldDrawCommand command;
            command.index_count = 3;
            command.diagnostic_identity.key.tier = 1;
            command.diagnostic_span = {-32, 64};
            EXPECT_TRUE(prepare(command));
            if (failure == 0 || failure == 3) {
                EXPECT_TRUE(FarWorldDiagnosticDraw::Write(command.index_count));
            }
            return FarWorldSubmitStats{.draws = failure == 0 ? 1u : 0u,
                                       .indices = failure == 0 ? 3u : 0u,
                                       .refused = failure == 0 ? 0u : 1u,
                                       .water_indices = 0};
        };
        SetEntryState(false);
        GBufferDiagnosticCapture capture(targets_, table_);
        EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
        EXPECT_EQ(capture.attachment_failed(), failure != 0);
        EXPECT_EQ(capture.complete(), failure == 0);
        EXPECT_FALSE(capture.refused());
        EXPECT_TRUE(table_.complete_coverage());
        EXPECT_EQ(table_.resolve(1) != nullptr, failure == 0 || failure == 3);
        ExpectEntryState(false);
    }
}

// Model a driver link refusal through GLAD, forwarding all other real GL work.
class ImpostorLinkRefusal {
public:
    ImpostorLinkRefusal() {
        Active() = this;
        glGetProgramiv = GetProgram;
    }
    ~ImpostorLinkRefusal() {
        glGetProgramiv = previous_;
        Active() = nullptr;
    }
    ImpostorLinkRefusal(const ImpostorLinkRefusal&) = delete;
    ImpostorLinkRefusal& operator=(const ImpostorLinkRefusal&) = delete;
    bool refused() const {
        return refused_;
    }

private:
    static ImpostorLinkRefusal*& Active() {
        static ImpostorLinkRefusal* probe = nullptr;
        return probe;
    }
    static void APIENTRY GetProgram(GLuint program, GLenum name, GLint* value) {
        auto& probe = *Active();
        probe.previous_(program, name, value);
        // Only the impostor declares this active uniform. Refuse both the
        // cached program and any source-link retry, regardless of load order.
        if (name == GL_LINK_STATUS && *value == GL_TRUE &&
            glGetUniformLocation(program, "u_quadExtent") >= 0) {
            *value = GL_FALSE;
            probe.refused_ = true;
        }
    }
    decltype(glGetProgramiv) previous_ = glGetProgramiv;
    bool refused_ = false;
};

class UnavailableImpostorGl : public DiagnosticAttributionGl {
protected:
    void SetUp() override {
        ASSERT_TRUE(gl_.ready());
        ImpostorLinkRefusal refusal;
        DiagnosticAttributionGl::SetUp();
        ASSERT_TRUE(refusal.refused());
    }
};
} // namespace

TEST_F(UnavailableImpostorGl, UnavailableProducerProgramFailsAnAttachedCapture) {
    // Confirm both the empty queue and a real queued leaf; no unsupported
    // record from another producer may hide the missing impostor record.
    const glm::vec3 position(200, 12, 0);
    SubmittedLiveTerrain support;
    support.add_origin({192, 0, 0});
    ASSERT_TRUE(support.covers(position));
    auto input = input_;
    input.resident_live_terrain = &support;
    input.tree_impostor_enabled = true;
    input.tree_impostor_grid = 1;
    input.tree_impostor_radius = 1;
    for (const bool queued : {false, true}) {
        if (queued) {
            ASSERT_NE(AddMesh(TreeMeshPrefix() + "diagnostic-leaf.lmesh", position), nullptr);
        }
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            table_.clear();
            input.far_selection.effective = mode;
            ctx_.far_world_ladder = mode == FarWorldMode::Ladder;
            GBufferDiagnosticCapture capture(targets_, table_);
            SetEntryState(false);
            const auto stats = pass_.execute(ctx_, entities_, input);
            EXPECT_EQ(stats.invalid_program_refusals, queued ? 1u : 0u);
            EXPECT_EQ(capture.complete(), !queued);
            EXPECT_EQ(table_.complete_coverage(), !queued);
            if (queued) {
                Contains(table_.json(), "tree_impostor_fragment_output_unavailable");
                const auto document = nlohmann::json::parse(table_.json());
                ASSERT_EQ(document.at("draws").size(), 1u);
                EXPECT_EQ(document.at("draws").front().at("lod"), 3u);
            } else {
                EXPECT_EQ(table_.resolve(1), nullptr);
            }
            ExpectEntryState(false);
            EXPECT_TRUE(targets_.reset());
        }
    }
}

TEST_F(DiagnosticAttributionGl, WritersRequireAttachmentAndCompletionRequiresLeaseRelease) {
    GBufferDiagnosticCapture capture(targets_, table_);
    auto* base = pass_.instanced_static_mesh_shader().get();
    const auto empty = table_.json();
    EXPECT_EQ(capture.variant(base, false), base);
    capture.write(*base, Submission());
    EXPECT_EQ(table_.json(), empty);
    EXPECT_FALSE(capture.complete());

    SetEntryState(false);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(base, false);
    ASSERT_NE(shader, base);
    ASSERT_TRUE(shader->IsValid());
    capture.write(*shader, Submission());
    EXPECT_TRUE(table_.complete_coverage());
    EXPECT_FALSE(capture.complete());
    EXPECT_FALSE(targets_.reset());
    EXPECT_FALSE(targets_.ensure(false, {}));
    EXPECT_FALSE(targets_.ensure(true, {16, 16}, 7));
    ExpectEntryState(false);

    capture.detach();
    EXPECT_TRUE(capture.complete());
    const auto recorded = table_.json();
    EXPECT_EQ(capture.variant(nullptr, true), nullptr);
    EXPECT_EQ(capture.variant(base, false), base);
    capture.write(*shader, Submission());
    EXPECT_EQ(table_.json(), recorded);
    EXPECT_TRUE(capture.complete());
    ExpectEntryState(false);
    EXPECT_TRUE(targets_.reset());
    EXPECT_FALSE(capture.attach(pass_.gbuffer(), {32, 32}));
    Contains(table_.json(), "diagnostic_continuation_extent_mismatch");
    EXPECT_FALSE(capture.complete());
}

TEST_F(DiagnosticAttributionGl, UnavailableProducerProgramFailsAnAttachedCapture) {
    // Exercise both pointer absence and failed-link Shader objects, in both modes.
    Shader invalid("test/missing.vert", "test/missing.frag");
    ASSERT_FALSE(invalid.IsValid());
    for (const bool ladder : {false, true}) {
        for (auto* unavailable : {static_cast<Shader*>(nullptr), &invalid}) {
            table_.clear();
            GBufferDiagnosticCapture capture(targets_, table_);
            EXPECT_EQ(capture.variant(unavailable, ladder), unavailable);
            ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
            EXPECT_EQ(capture.variant(unavailable, ladder), unavailable);
            capture.detach();
            EXPECT_FALSE(capture.complete());
            EXPECT_FALSE(table_.complete_coverage());
            Contains(table_.json(), "diagnostic_base_shader_unavailable");
            EXPECT_TRUE(targets_.reset());
        }
    }

    // An empty skinned view must not bypass unavailable-program invalidation.
    pass_.reset_shaders();
    isolation_.layer_mask = Luminumbra::Client::ScenarioHarness::IsolationLayer::Skinned;
    for (const bool empty : {true, false}) {
        if (!empty) {
            const auto actor = entities_.create();
            entities_.emplace<Luminumbra::Components::TransformComponent>(actor);
            entities_.emplace<Luminumbra::Components::SkinnedMeshComponent>(actor);
            entities_.emplace<luminumbra::animation::AnimationPlayerComponent>(actor);
        }
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            table_.clear();
            input_.far_selection.effective = mode;
            GBufferDiagnosticCapture capture(targets_, table_);
            SetEntryState(true);
            const auto stats = pass_.execute(ctx_, entities_, input_);
            EXPECT_EQ(stats.invalid_program_refusals, empty ? 0u : 1u);
            EXPECT_FALSE(capture.complete());
            EXPECT_FALSE(table_.complete_coverage());
            Contains(table_.json(), "diagnostic_base_shader_unavailable");
            EXPECT_TRUE(targets_.reset());
            ExpectEntryState(true);
        }
    }
}

TEST_F(DiagnosticAttributionGl, UnsupportedSubmissionRemainsIncompleteAfterTableReset) {
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(pass_.instanced_static_mesh_shader().get(), false);
    ASSERT_NE(shader, pass_.instanced_static_mesh_shader().get());
    auto submission = Submission();
    submission.provenance = DiagnosticProvenance::Unsupported;
    capture.write(*shader, submission);
    capture.detach();
    EXPECT_FALSE(capture.complete());
    table_.clear();
    EXPECT_TRUE(table_.complete_coverage());
    EXPECT_FALSE(capture.complete());
}

TEST_F(DiagnosticAttributionGl, ExhaustedWriterAndUnsupportedRefuseWithoutGrowingOrThrowing) {
    for (const bool unsupported : {false, true}) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        Shader* shader = capture.variant(pass_.instanced_static_mesh_shader().get(), false);
        ASSERT_NE(shader, pass_.instanced_static_mesh_shader().get());
        ASSERT_TRUE(shader->IsValid());
        const auto program = RenderProbe::Program(shader->handle());
        const auto location = glGetUniformLocation(program, "u_diagnosticIds");
        ASSERT_GE(location, 0);
        // Start with a real nonzero identity to detect stale IDs after refusal.
        capture.write(*shader, Submission());
        std::array<GLuint, 4> identity{};
        glGetUniformuiv(program, location, identity.data());
        ASSERT_NE(identity, DiagnosticId{});
        FillRegistry(2);
        const auto full = table_.json();
        EXPECT_FALSE(capture.refused());
        if (unsupported) {
            EXPECT_NO_THROW(capture.unsupported("unsupported"));
        } else {
            EXPECT_NO_THROW(capture.write(*shader, Submission()));
        }
        EXPECT_TRUE(capture.refused());
        EXPECT_FALSE(capture.complete());
        EXPECT_EQ(table_.json(), full);
        EXPECT_EQ(table_.resolve(65537), nullptr);
        EXPECT_NO_THROW(capture.write(*shader, Submission()));
        EXPECT_NO_THROW(capture.unsupported("unsupported"));
        glGetUniformuiv(program, location, identity.data());
        EXPECT_EQ(identity, DiagnosticId{});
        EXPECT_EQ(table_.json(), full);
    }
    table_.clear();
    GBufferDiagnosticCapture fresh(table_);
    EXPECT_FALSE(fresh.refused());
    EXPECT_NO_THROW(fresh.unsupported("unsupported"));
    EXPECT_FALSE(fresh.refused());
    EXPECT_FALSE(table_.complete_coverage());
    EXPECT_FALSE(fresh.complete());
}

TEST_F(DiagnosticAttributionGl, ExhaustedDoubleSidedSubmissionRestoresCallerGlState) {
    ASSERT_NE(AddMesh(), nullptr);
    for (const bool cull : {false, true}) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        FillRegistry();
        const auto full = table_.json();
        SetEntryState(cull);
        GLuint query = 0;
        glGenQueries(1, &query);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
        glEndQuery(GL_PRIMITIVES_GENERATED);
        GLuint primitives = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
        glDeleteQueries(1, &query);
        EXPECT_EQ(primitives, 1u);
        EXPECT_TRUE(capture.refused());
        EXPECT_FALSE(capture.complete());
        EXPECT_EQ(table_.json(), full);
        EXPECT_EQ(table_.resolve(65537), nullptr);
        ExpectEntryState(cull);
    }
}

TEST_F(DiagnosticAttributionGl, InactivePassDoesNoSnapshotOrRestoreOnNormalAndExceptionalExits) {
    // Suppress producers so their pre-existing state work cannot hide pass work.
    isolation_.layer_mask = 0;
    for (const bool replay : {false, true}) {
        ctx_.frozen_replay = replay;
        for (const bool external : {false, true}) {
            SetEntryState(true);
            const GBufferPass::CallerState caller{.cull_enabled = GL_TRUE};
            PassStateProbe probe;
            EXPECT_NO_THROW(external ? pass_.execute_external(ctx_, entities_, input_)
                                     : pass_.execute(ctx_, entities_, input_, caller));
            EXPECT_EQ(probe.integer_queries, 0u);
            EXPECT_EQ(probe.enabled_queries, external ? 1u : 0u);
            EXPECT_EQ(probe.vao_binds, 0u);
            EXPECT_EQ(probe.combined_fbo_binds, 2u); // Pass target, then normal unbind.
            EXPECT_EQ(probe.draw_fbo_binds, 0u);
            EXPECT_EQ(probe.read_fbo_binds, 0u);
        }
    }
    isolation_.layer_mask = Luminumbra::Client::ScenarioHarness::IsolationLayer::Terrain;
    input_.submit_terrain_chunks = [](const glm::vec4(&)[6]) -> TerrainSubmitStats {
        throw std::runtime_error("producer failure");
    };
    for (const bool replay : {false, true}) {
        ctx_.frozen_replay = replay;
        for (const bool external : {false, true}) {
            SetEntryState(true);
            const GBufferPass::CallerState caller{.cull_enabled = GL_TRUE};
            PassStateProbe probe;
            EXPECT_THROW(external ? pass_.execute_external(ctx_, entities_, input_)
                                  : pass_.execute(ctx_, entities_, input_, caller),
                         std::runtime_error);
            EXPECT_EQ(probe.integer_queries, 0u);
            EXPECT_EQ(probe.enabled_queries, external ? 1u : 0u);
            EXPECT_EQ(probe.vao_binds, 0u);
            EXPECT_EQ(probe.combined_fbo_binds, 1u); // Devel also leaves the target on throw.
            EXPECT_EQ(probe.draw_fbo_binds, 0u);
            EXPECT_EQ(probe.read_fbo_binds, 0u);
        }
    }
}

TEST_F(DiagnosticAttributionGl, ActiveEmptyPassSnapshotsOnceAndRestoresOnEveryDispatch) {
    isolation_.layer_mask = 0;
    GLint max_buffers = 0;
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &max_buffers);
    ASSERT_GE(max_buffers, 7);
    ASSERT_LE(max_buffers, 32);
    // Reused storage: capabilities, texture/FBO bindings and the bounded MRT snapshot.
    const auto attachment_queries = 8u + static_cast<unsigned>(max_buffers);
    for (const bool replay : {false, true}) {
        ctx_.frozen_replay = replay;
        for (const bool cull : {false, true}) {
            table_.clear();
            GBufferDiagnosticCapture capture(targets_, table_);
            SetEntryState(cull);
            {
                PassStateProbe probe;
                EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
                EXPECT_EQ(probe.integer_queries, 3u + attachment_queries);
                EXPECT_EQ(probe.enabled_queries, 1u);
                EXPECT_EQ(probe.vao_binds, 1u);
                EXPECT_EQ(probe.combined_fbo_binds, 1u);
                EXPECT_EQ(probe.draw_fbo_binds, 7u);
                EXPECT_EQ(probe.read_fbo_binds, 1u);
            }
            ExpectEntryState(cull);
            // The fully filtered pass never certifies coverage.
            EXPECT_FALSE(capture.complete());
            Contains(table_.json(), "isolation_filtered_deferred_producer");
            EXPECT_TRUE(targets_.ensure(true, {16, 16}, 7));
            ASSERT_TRUE(targets_.ensure(true, {32, 32}, 7));
        }
    }
}

TEST_F(DiagnosticAttributionGl, FilteredDeferredLayersInvalidateCompletionEvenWhenPopulated) {
    namespace SH = Luminumbra::Client::ScenarioHarness;
    const auto actor = entities_.create();
    entities_.emplace<Luminumbra::Components::TransformComponent>(actor);
    entities_.emplace<Luminumbra::Components::SkinnedMeshComponent>(actor);
    entities_.emplace<luminumbra::animation::AnimationPlayerComponent>(actor);
    for (const std::uint32_t mask : {std::uint32_t{SH::IsolationLayer::Terrain},
                                     std::uint32_t{SH::IsolationLayer::Skinned},
                                     std::uint32_t{0}}) {
        isolation_.layer_mask = mask;
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
        EXPECT_FALSE(capture.complete());
        EXPECT_FALSE(table_.complete_coverage());
        Contains(table_.json(), "isolation_filtered_deferred_producer");
        EXPECT_TRUE(targets_.reset());
    }
}

TEST_F(DiagnosticAttributionGl, ExceptionalProducerRestoresCallerGlState) {
    input_.submit_terrain_chunks = [](const glm::vec4(&)[6]) -> TerrainSubmitStats {
        glDisable(GL_CULL_FACE);
        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        throw std::runtime_error("producer failure");
    };
    for (const bool replay : {false, true}) {
        ctx_.frozen_replay = replay;
        for (const bool cull : {false, true}) {
            table_.clear();
            GBufferDiagnosticCapture capture(targets_, table_);
            SetEntryState(cull);
            EXPECT_THROW(pass_.execute(ctx_, entities_, input_), std::runtime_error);
            EXPECT_FALSE(capture.complete());
            EXPECT_TRUE(targets_.reset());
            ExpectEntryState(cull);
        }
    }
}

TEST_F(DiagnosticAttributionGl, AuthoredIdentityBoundsPreserveDrawsAndRefuseOnlyCapture) {
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "diagnostic-authored-material";
    RenderViewDescription description;
    description.width = 32;
    description.height = 32;
    description.revision = 1;
    const auto projection = glm::perspectiveRH_ZO(
        glm::radians(45.0), 1.0, description.far_plane, description.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    // Borrowed test data outlives this local input, including on fatal assertions.
    auto input = input_;
    input.authored_view = &view;
    for (const std::size_t length :
         {0u, 1u, 506u, 507u, 508u, 509u, 1023u, 1024u, 1025u, 507u, 508u, 1u}) {
        SCOPED_TRACE(length);
        auto mesh = std::make_shared<StaticMesh>();
        mesh->identity = std::string(length, 'x');
        mesh->vertices = {{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                          {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                          {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}};
        mesh->indices = {0, 1, 2};
        auto snapshot = std::make_shared<StaticDrawSnapshot>();
        StaticDraw draw;
        draw.key = {"instance", "node", 0};
        draw.mesh = mesh;
        draw.material = material;
        draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        snapshot->draws.push_back(draw);
        input.authored_draws = snapshot;
        SetEntryState(false);
        if (length == 0) {
            // Empty identities already violate the production mesh contract.
            EXPECT_THROW(pass_.execute(ctx_, entities_, input), std::invalid_argument);
            table_.clear();
            SetEntryState(false);
            GBufferDiagnosticCapture capture(targets_, table_);
            EXPECT_THROW(pass_.execute(ctx_, entities_, input), std::invalid_argument);
            EXPECT_FALSE(capture.complete());
            EXPECT_TRUE(capture.attachment_failed());
            EXPECT_FALSE(capture.refused());
            EXPECT_EQ(table_.resolve(1), nullptr);
            ExpectEntryState(false);
            continue;
        }
        // The same immutable snapshot draws successfully with capture disabled.
        EXPECT_EQ(pass_.execute(ctx_, entities_, input).authored_draws, 1u);
        table_.clear();
        SetEntryState(false);
        GBufferDiagnosticCapture capture(targets_, table_);
        EXPECT_EQ(pass_.execute(ctx_, entities_, input).authored_draws, 1u);
        ExpectEntryState(false);
        const bool supported = length <= 507;
        EXPECT_EQ(capture.complete(), supported);
        EXPECT_EQ(capture.attachment_failed(), !supported);
        EXPECT_FALSE(capture.refused());
        EXPECT_EQ(table_.complete_coverage(), supported);
        const auto document = nlohmann::json::parse(table_.json());
        ASSERT_EQ(document.at("draws").size(), 1u);
        const auto& recorded = document.at("draws").front();
        EXPECT_EQ(recorded.at("supported"), supported);
        EXPECT_EQ(recorded.at("shader_variant"),
                  supported ? "static_asset" : "authored_static_surface");
        const auto& identity = document.at("meshes").front();
        if (supported) {
            std::string expected = "authored/";
            for (std::size_t byte = 0; byte < length; ++byte) {
                expected += "78";
            }
            EXPECT_EQ(identity.at("generated"), expected);
            EXPECT_EQ(identity.at("provenance"), DiagnosticProvenance::Mesh);
        } else {
            EXPECT_FALSE(identity.contains("generated"));
            EXPECT_EQ(identity.at("provenance"), DiagnosticProvenance::Unsupported);
        }
    }
}

TEST_F(DiagnosticAttributionGl, AuthoredUpgradeRestoresLiveCallerFramebuffers) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "diagnostic-authored-triangle";
    mesh->vertices = {{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                      {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                      {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}};
    mesh->indices = {0, 1, 2};
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "diagnostic-authored-material";
    auto snapshot = std::make_shared<StaticDrawSnapshot>();
    StaticDraw draw;
    draw.key = {"instance", "node", 0};
    draw.mesh = mesh;
    draw.material = material;
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    snapshot->draws.push_back(draw);
    RenderViewDescription description;
    description.width = 32;
    description.height = 32;
    description.revision = 1;
    const auto projection = glm::perspectiveRH_ZO(
        glm::radians(45.0), 1.0, description.far_plane, description.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    auto input = input_;
    input.authored_draws = snapshot;
    input.authored_view = &view;

    // External, draw-only, read-only, both, default, and initially absent targets.
    // Each of these six states exercises success and failures before/after upgrade.
    for (unsigned bindings = 0; bindings < 6; ++bindings) {
        for (unsigned failure = 0; failure < 3; ++failure) {
            SCOPED_TRACE(testing::Message() << bindings << ":" << failure);
            pass_.destroy_gbuffer(resources_);
            if (bindings != 5) {
                pass_.init_gbuffer(resources_, 32, 32);
            }
            const GLuint old_fbo = RenderProbe::Framebuffer(pass_.gbuffer());
            SetEntryState(true);
            const GLuint draw_fbo = bindings >= 4 ? 0 : (bindings & 1u) ? old_fbo : entry_fbos_[0];
            const GLuint read_fbo = bindings >= 4 ? 0 : (bindings & 2u) ? old_fbo : entry_fbos_[1];
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            ASSERT_EQ(glGetError(), GL_NO_ERROR);
            input.authored_temporal_enabled = failure == 2;
            input.submit_terrain_chunks = [failure](const glm::vec4(&)[6]) {
                if (failure == 1) {
                    throw std::runtime_error("producer failure after upgrade");
                }
                return TerrainSubmitStats{};
            };
            table_.clear();
            GBufferDiagnosticCapture capture(targets_, table_);
            PassStateProbe probe(old_fbo);
            if (failure == 2) {
                EXPECT_THROW(pass_.execute(ctx_, entities_, input), std::invalid_argument);
                EXPECT_EQ(RenderProbe::Framebuffer(pass_.gbuffer()), old_fbo);
            } else {
                if (failure == 1) {
                    EXPECT_THROW(pass_.execute(ctx_, entities_, input), std::runtime_error);
                } else {
                    EXPECT_EQ(pass_.execute(ctx_, entities_, input).authored_draws, 1u);
                }
                ASSERT_NE(RenderProbe::Framebuffer(pass_.gbuffer()), old_fbo);
                EXPECT_TRUE(resources_.valid(pass_.gbuffer().target));
                ASSERT_NE(RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().authored()), 0u);
            }
            const auto expected = [&](GLuint binding) {
                return old_fbo != 0 && binding == old_fbo
                           ? RenderProbe::Framebuffer(pass_.gbuffer())
                           : binding;
            };
            for (const GLenum target :
                 {GLenum{GL_DRAW_FRAMEBUFFER_BINDING}, GLenum{GL_READ_FRAMEBUFFER_BINDING}}) {
                GLint current = 0;
                glGetIntegerv(target, &current);
                EXPECT_EQ(static_cast<GLuint>(current),
                          expected(target == GL_DRAW_FRAMEBUFFER_BINDING ? draw_fbo : read_fbo));
                if (current != 0) {
                    EXPECT_EQ(glIsFramebuffer(static_cast<GLuint>(current)), GL_TRUE);
                }
            }
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
        }
    }
}

TEST_F(DiagnosticAttributionGl, PropVariationReachesBakedAndInstancedSurfaces) {
    using namespace Luminumbra::Components;
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 32, 32);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    GLuint lut = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &lut);
    glTextureStorage2D(lut, 1, GL_RGBA8, 1, 4);
    constexpr std::array<unsigned char, 4> flat{0, 128, 192, 0};
    glTextureParameteri(lut, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(lut, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glClearTexImage(lut, 0, GL_RGBA, GL_UNSIGNED_BYTE, flat.data());
    ctx_.material_lut = RenderProbe::Texture(ctx_, "material_lut", lut);

    RenderViewDescription description;
    description.width = description.height = 32;
    description.revision = 1;
    const auto projection = glm::perspectiveRH_ZO(
        glm::radians(45.0), 1.0, description.far_plane, description.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "variation-triangle";
    mesh->vertices = {{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                      {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                      {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}};
    mesh->indices = {0, 1, 2};
    mesh->wear.assign(3, {255, 255, 128, 128});
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "variation-paint";
    material->base_color = {.5, .5, .5, 1};
    material->roughness = .5;
    material->metallic = 0;
    material->wear.enabled = true;
    material->wear.layer_roughness = .2;
    material->wear.grime_color = {.4, .4, .4};
    material->wear.grime_roughness = .3;

    constexpr std::array seeds{3u, 14u};
    constexpr std::array offsets{-1.f, 1.f};
    const std::array entities{entities_.create(), entities_.create()};
    using Pixel = std::array<unsigned char, 4>;
    for (const bool baked : {true, false}) {
        SCOPED_TRACE(baked);
        auto input = input_;
        if (baked) {
            input.authored_view = &view;
        } else {
            // A bevel with smooth normals deviating from the geometric face normal.
            constexpr auto path = "test/variation";
            pass_.register_cached_mesh(
                path,
                MeshLoader::CreateFromArrays({{{-1, -1, -5}, {.8f, 0, .6f}, {0, 0}},
                                              {{1, -1, -5}, {.8f, 0, .6f}, {1, 0}},
                                              {{0, 1, -5}, {.8f, 0, .6f}, {.5f, 1}}},
                                             {0, 1, 2}));
            for (std::size_t i = 0; i < entities.size(); ++i) {
                entities_.emplace<TransformComponent>(entities[i]).position = {offsets[i], 0, 0};
                auto& part = entities_.emplace<StaticMeshComponent>(entities[i]);
                part.meshPath = path;
                part.materialId = 23; // Untextured, outside the terrain macro tint band.
            }
        }
        using Luminumbra::Props::StoryPlacement;
        using Luminumbra::Props::StoryState;
        const auto place = [&](PropVariationRanges ranges, StoryState left) {
            auto snapshot = std::make_shared<StaticDrawSnapshot>();
            for (std::size_t i = 0; i < seeds.size(); ++i) {
                const StoryPlacement story{i == 0 ? left : StoryState{}, 75};
                if (baked) {
                    StaticDraw draw;
                    draw.story = story;
                    draw.key = {std::to_string(i), "face", 0};
                    draw.mesh = mesh;
                    draw.material = material;
                    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
                    draw.model[12] = offsets[i];
                    draw.variation = ranges.Sample(seeds[i]);
                    snapshot->draws.push_back(draw);
                } else {
                    entities_.emplace_or_replace<PropAppearance>(
                        entities[i], PropAppearance{ranges, seeds[i], story});
                }
            }
            if (baked) {
                input.authored_draws = snapshot;
            }
        };
        const auto readback = [&](bool diagnostic = false) {
            table_.clear();
            std::optional<GBufferDiagnosticCapture> capture;
            if (diagnostic) {
                capture.emplace(targets_, table_);
            }
            const auto stats = pass_.execute(ctx_, entities_, input);
            EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
            EXPECT_EQ(stats.authored_draws, baked ? 2u : 0u);
            if (capture.has_value()) {
                EXPECT_TRUE(capture->complete());
                EXPECT_NE(table_.resolve(2), nullptr);
            }
            std::array<Pixel, 2> pair{};
            glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pass_.gbuffer()));
            glReadBuffer(GL_COLOR_ATTACHMENT2);
            glReadPixels(8, 15, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pair[0].data());
            glReadPixels(23, 15, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pair[1].data());
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
            return pair;
        };
        const auto render = [&](PropVariationRanges ranges, bool diagnostic = false) {
            place(ranges, {});
            return readback(diagnostic);
        };
        const auto plain = render({});
        EXPECT_EQ(plain[0], plain[1]);
        EXPECT_GT(plain[0][0], 100);
        const auto tint = render({.tint = .25f});
        EXPECT_GT(tint[1][0] - tint[0][0], 10);
        EXPECT_GT(tint[0][2] - tint[1][2], 10);
        EXPECT_EQ(tint[0][3], tint[1][3]);
        const auto dirt = render({.dirt = 1});
        EXPECT_GT(dirt[1][1] - dirt[0][1], 10);
        EXPECT_GT(dirt[0][3] - dirt[1][3], 10);
        const auto edges = render({.edgeWear = 1});
        EXPECT_GT(edges[0][1] - edges[1][1], 10);
        EXPECT_GT(edges[1][3] - edges[0][3], 10);
        EXPECT_EQ(render({.edgeWear = 1}, true), edges);
        EXPECT_EQ(render({}), plain);

        place({}, {.age = 255});
        const auto worn = readback();
        EXPECT_LT(worn[0][3] + 25, plain[0][3]);
        EXPECT_EQ(worn[1], plain[1]);
        EXPECT_EQ(readback(true), worn);
        place({}, {.neglect = 255});
        const auto dirty = readback();
        EXPECT_LT(dirty[0][2] + 10, plain[0][2]);
        place({}, {.burn = 255});
        const auto burnt = readback();
        EXPECT_LT(burnt[0][0] + 40, plain[0][0]);
        EXPECT_GT(burnt[0][3], plain[0][3]);
        EXPECT_EQ(burnt[1], plain[1]);

        // Leave both the ECS and the immutable draw snapshot untouched.
        place({}, {.flags = StoryState::decay});
        ctx_.world_tick = 75;
        EXPECT_EQ(readback(), plain);
        ctx_.world_tick += 255 * 5400;
        const auto elapsed = readback();
        EXPECT_NE(elapsed[0], plain[0]);
        EXPECT_EQ(elapsed[1], plain[1]);
        EXPECT_EQ(readback(), elapsed);
        ctx_.world_tick = 75;
        EXPECT_EQ(readback(), plain);
    }
    glDeleteTextures(1, &lut);
}

TEST_F(DiagnosticAttributionGl, StoryCoverageFollowsExposureAndWorldHeight) {
    using Luminumbra::Props::StoryState;
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 32, 32);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    RenderViewDescription description;
    description.width = description.height = 32;
    description.revision = 1;
    const auto projection = glm::perspectiveRH_ZO(
        glm::radians(45.0), 1.0, description.far_plane, description.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    input_.authored_view = &view;

    // Isolate exposure from bevels and crevices with a flat, open wear bake.
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "story-panel";
    mesh->vertices = {{{-1, -1, -5}, {0, 1, 0}, {0, 0}},
                      {{1, -1, -5}, {0, 1, 0}, {1, 0}},
                      {{1, 1, -5}, {0, 1, 0}, {1, 1}},
                      {{-1, 1, -5}, {0, 1, 0}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    mesh->wear.assign(4, {0, 0, 255, 128});
    mesh->bounds = {{-1, -1, -5}, {1, 1, -5}};
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "story-paint";
    material->base_color = {.5, .5, .5, 1};
    material->roughness = .5;
    material->metallic = 0;
    StaticDrawSnapshot source;
    auto& draw = source.draws.emplace_back();
    draw.key = {"panel", "face", 0};
    draw.mesh = mesh;
    draw.material = material;
    using Pixel = std::array<unsigned char, 4>;
    const auto render = [&](StoryState story) {
        input_.authored_draws = PlaceStaticDraws(
            source, "panel", kStaticIdentity, 1, PropAppearance{.story = {story, 0}});
        const auto stats = pass_.execute(ctx_, entities_, input_);
        EXPECT_EQ(stats.authored_draws, 1u);
        std::array<std::array<Pixel, 12>, 12> pixels{};
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pass_.gbuffer()));
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(10, 10, 12, 12, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixels;
    };
    ctx_.world_tick = 2000000;
    const auto plain = render({});
    const auto aged = render({.age = 255});
    EXPECT_EQ(render({.age = 255}), aged);
    for (std::size_t y = 0; y < plain.size(); ++y) {
        for (std::size_t x = 0; x < plain[y].size(); ++x) {
            EXPECT_EQ(plain[y][x], (Pixel{128, 128, 128, 128}));
            EXPECT_GT(aged[y][x][1], aged[y][x][2] + 10);
            EXPECT_GT(aged[y][x][3], plain[y][x][3] + 20);
        }
    }
    SurfaceWeatherFrame shelter;
    shelter.profiles["matte_dielectric"] = glm::vec4(0);
    shelter.local.roof = {-1, -6, 1, 1};
    for (int i = 0; i < 4; ++i) {
        shelter.local.heights[i] = glm::vec4(4);
    }
    ctx_.surface_weather = &shelter;
    EXPECT_EQ(render({.age = 255}), plain);
    auto metal = std::make_shared<StaticMaterial>(*material);
    metal->identity = "story-iron";
    metal->metallic = 1;
    shelter.profiles["painted_worn_metal"] = glm::vec4(0);
    draw.material = metal;
    const auto rusty = render({.age = 255});
    EXPECT_GT(rusty[6][6][0], rusty[6][6][1] + 25);
    EXPECT_GT(rusty[6][6][3], plain[6][6][3]);
    draw.material = material;
    ctx_.surface_weather = nullptr;
    EXPECT_EQ(render({.age = 255}), aged);

    // Row six is 6.47 cm above the placement. Row four is below the waterline.
    const auto flood = render({.flood_line = 8});
    EXPECT_EQ(flood[10], plain[10]);
    EXPECT_LT(flood[6][6][0], flood[4][6][0]);
    EXPECT_LT(flood[4][6][0], plain[4][6][0]);
    EXPECT_GT(flood[4][6][3], plain[4][6][3]);
    const auto cracked = render({.damage = 255});
    const auto patched = render({.damage = 255, .flags = StoryState::repaired});
    EXPECT_LT(cracked[6][5][0], plain[6][5][0]);
    EXPECT_GT(patched[6][5][0], plain[6][5][0]);
    EXPECT_EQ(cracked[0][0], plain[0][0]);
    EXPECT_EQ(render({}), plain);
}

TEST_F(DiagnosticAttributionGl, SuccessfulInstancesRecordDistinctIdentitiesAndResolvedLods) {
    const std::string base = "test/diagnostic_leaf.lmesh";
    ASSERT_NE(AddMesh(base), nullptr);
    ASSERT_NE(AddMesh(base, {1, 0, 0}), nullptr);
    ASSERT_NE(AddMesh(base, {0, 0, -200}), nullptr);
    pass_.register_cached_mesh("test/diagnostic_leaf.lod1.lmesh",
                               MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                             {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                             {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                            {0, 1, 2}));
    GBufferDiagnosticCapture capture(targets_, table_);
    SetEntryState(false);
    GLuint query = 0;
    glGenQueries(1, &query);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
    glEndQuery(GL_PRIMITIVES_GENERATED);
    GLuint primitives = 0;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    glDeleteQueries(1, &query);
    EXPECT_EQ(primitives, 3u);
    EXPECT_FALSE(capture.refused());
    EXPECT_TRUE(table_.complete_coverage());
    const auto document = nlohmann::json::parse(table_.json());
    ASSERT_EQ(document.at("draws").size(), 3u);
    ASSERT_EQ(document.at("meshes").size(), 2u);
    std::array<unsigned, 2> lod_counts{};
    for (std::uint32_t id = 1; id <= 3; ++id) {
        const auto* identity = table_.resolve(id);
        ASSERT_NE(identity, nullptr);
        EXPECT_TRUE(ValidDiagnosticId(*identity));
        EXPECT_EQ((*identity)[0], id);
        ASSERT_LE((*identity)[2], 1u);
        ++lod_counts[(*identity)[2]];
        const auto& recorded = document.at("draws").at(id - 1);
        EXPECT_EQ(recorded.at("lod"), (*identity)[2]);
        EXPECT_EQ(recorded.at("shader_variant"), "instanced_static_mesh");
        const auto& resolved_mesh = document.at("meshes").at((*identity)[1] - 1);
        EXPECT_EQ(resolved_mesh.at("path"),
                  (*identity)[2] == 0 ? base : "test/diagnostic_leaf.lod1.lmesh");
    }
    EXPECT_EQ(lod_counts, (std::array<unsigned, 2>{2, 1}));
    EXPECT_EQ(table_.resolve(4), nullptr);
    ExpectEntryState(false);
}

void DiagnosticAttributionGl::ExpectInvalidMetadata(bool excessive_path) {
    const std::string path = excessive_path ? std::string(1025, 'a') : "test/diagnostic_leaf";
    auto* mesh = AddMesh(path);
    ASSERT_NE(mesh, nullptr);
    if (!excessive_path) {
        mesh->indexCount = static_cast<std::uint32_t>(std::numeric_limits<GLsizei>::max()) + 1u;
    }
    table_.clear();
    GBufferDiagnosticCapture capture(targets_, table_);
    SetEntryState(true);
    GLuint query = 0;
    glGenQueries(1, &query);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    EXPECT_NO_THROW(pass_.execute(ctx_, entities_, input_));
    glEndQuery(GL_PRIMITIVES_GENERATED);
    GLuint primitives = 1;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    glDeleteQueries(1, &query);
    // An excessive identity path is still drawn (the scene must not change); an
    // unrepresentable index count cannot be submitted at all.
    EXPECT_EQ(primitives, excessive_path ? 1u : 0u);
    EXPECT_FALSE(capture.complete());
    EXPECT_FALSE(table_.complete_coverage());
    const auto document = nlohmann::json::parse(table_.json());
    ASSERT_FALSE(document.at("draws").empty());
    if (excessive_path) {
        EXPECT_EQ(document.at("draws").back().at("supported"), false);
        for (const auto& recorded : document.at("meshes")) {
            EXPECT_NE(recorded.at("path"), path);
        }
    }
    EXPECT_EQ(document.at("draws").back().at("shader_variant"),
              excessive_path ? "static_mesh_identity_path_limit"
                             : "diagnostic_static_mesh_index_count");
    ExpectEntryState(true);
}

TEST_F(DiagnosticAttributionGl, InvalidIndexCountRecordsIncompleteCoverageWithoutDrawing) {
    ExpectInvalidMetadata(false);
}

TEST_F(DiagnosticAttributionGl, ExcessivePathRecordsIncompleteCoverageAndStillDraws) {
    ExpectInvalidMetadata(true);
}

TEST_F(DiagnosticAttributionGl, JsonBudgetRefusalIsStickyWithoutGrowingOrThrowing) {
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    Shader* shader = capture.variant(pass_.instanced_static_mesh_shader().get(), false);
    ASSERT_NE(shader, pass_.instanced_static_mesh_shader().get());
    auto submission = Submission();
    const std::string escaped(1024, '\n');
    submission.shader_variant = escaped;
    DiagnosticId id{};
    std::uint32_t accepted = 0;
    for (; accepted < 65536; ++accepted) {
        if (!table_.submit(submission, id)) {
            break;
        }
    }
    ASSERT_GT(accepted, 0u);
    ASSERT_LT(accepted, 65536u);
    const auto full = table_.json();
    EXPECT_LE(full.size(), 16u * 1024u * 1024u);
    EXPECT_NO_THROW(capture.write(*shader, submission));
    EXPECT_TRUE(capture.refused());
    EXPECT_FALSE(capture.complete());
    EXPECT_NO_THROW(capture.write(*shader, Submission()));
    EXPECT_NO_THROW(capture.unsupported("unsupported"));
    EXPECT_EQ(table_.json(), full);
}

TEST_F(DiagnosticAttributionGl, InvalidIdentityRefusesWithoutReusingThePreviousId) {
    const std::string malformed_utf8(1, static_cast<char>(0xff));
    auto invalid = Submission();
    invalid.lod = 256;
    auto unknown = Submission();
    unknown.ownership = static_cast<DiagnosticOwnership>(0);
    auto missing = Submission();
    missing.mesh_path = {};
    auto malformed = Submission();
    malformed.shader_variant = malformed_utf8;
    for (const auto& submission : {invalid, unknown, missing, malformed}) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        Shader* shader = capture.variant(pass_.instanced_static_mesh_shader().get(), false);
        ASSERT_NE(shader, pass_.instanced_static_mesh_shader().get());
        capture.write(*shader, Submission());
        const auto before = table_.json();
        EXPECT_NO_THROW(capture.write(*shader, submission));
        EXPECT_TRUE(capture.refused());
        EXPECT_FALSE(capture.complete());
        EXPECT_NO_THROW(capture.write(*shader, Submission()));
        EXPECT_EQ(table_.json(), before);
        const auto program = RenderProbe::Program(shader->handle());
        const auto location = glGetUniformLocation(program, "u_diagnosticIds");
        ASSERT_GE(location, 0);
        DiagnosticId identity{};
        glGetUniformuiv(program, location, identity.data());
        EXPECT_EQ(identity, DiagnosticId{});
    }
}

namespace {
// Forward to real GL while observing lease ownership at the detach call itself.
class AttachmentProbe {
public:
    AttachmentProbe(DiagnosticTargets& targets, GLuint framebuffer)
        : targets_(targets)
        , framebuffer_(framebuffer) {
        Active() = this;
        glFramebufferTexture2D = Attach;
        glDrawBuffers = DrawBuffers;
        glCheckFramebufferStatus = CheckStatus;
        glGetIntegerv = GetInteger;
    }
    ~AttachmentProbe() {
        glFramebufferTexture2D = attach_;
        glDrawBuffers = draw_buffers_;
        glCheckFramebufferStatus = check_status_;
        glGetIntegerv = get_integer_;
        Active() = nullptr;
    }
    AttachmentProbe(const AttachmentProbe&) = delete;
    AttachmentProbe& operator=(const AttachmentProbe&) = delete;

    bool incomplete = false;
    bool incomplete_storage = false;
    GLint max_buffers = 0;
    GLint max_attachments = 0;
    unsigned detaches = 0;
    unsigned buffer_writes = 0;
    bool released_before_detach = false;

private:
    static AttachmentProbe*& Active() {
        static AttachmentProbe* probe = nullptr;
        return probe;
    }
    static void APIENTRY
    Attach(GLenum target, GLenum point, GLenum kind, GLuint texture, GLint level) {
        auto& probe = *Active();
        if (point == GL_COLOR_ATTACHMENT6 && texture == 0) {
            ++probe.detaches;
            probe.released_before_detach = probe.targets_.reset();
        }
        probe.attach_(target, point, kind, texture, level);
    }
    static void APIENTRY DrawBuffers(GLsizei count, const GLenum* buffers) {
        auto& probe = *Active();
        ++probe.buffer_writes;
        probe.draw_buffers_(count, buffers);
    }
    static GLenum APIENTRY CheckStatus(GLenum target) {
        auto& probe = *Active();
        GLint bound = 0;
        probe.get_integer_(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
        if (probe.incomplete && static_cast<GLuint>(bound) == probe.framebuffer_) {
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        }
        if (probe.incomplete_storage && static_cast<GLuint>(bound) != probe.framebuffer_) {
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        }
        return probe.check_status_(target);
    }
    static void APIENTRY GetInteger(GLenum name, GLint* value) {
        auto& probe = *Active();
        if (name == GL_MAX_DRAW_BUFFERS && probe.max_buffers != 0) {
            *value = probe.max_buffers;
        } else if (name == GL_MAX_COLOR_ATTACHMENTS && probe.max_attachments != 0) {
            *value = probe.max_attachments;
        } else {
            probe.get_integer_(name, value);
        }
    }
    DiagnosticTargets& targets_;
    GLuint framebuffer_;
    decltype(glFramebufferTexture2D) attach_ = glFramebufferTexture2D;
    decltype(glDrawBuffers) draw_buffers_ = glDrawBuffers;
    decltype(glCheckFramebufferStatus) check_status_ = glCheckFramebufferStatus;
    decltype(glGetIntegerv) get_integer_ = glGetIntegerv;
};

class GBufferLeaseGl : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(context_.ready());
        CreateGBufferTargets(gbuffer_, registry_, 32, 32);
        ASSERT_NE(RenderProbe::Framebuffer(gbuffer_), 0u);
        glGetIntegerv(GL_MAX_DRAW_BUFFERS, &buffer_count_);
        ASSERT_GE(buffer_count_, 7);
        ASSERT_LE(buffer_count_, static_cast<GLint>(buffers_.size()));
        buffers_[0] = GL_COLOR_ATTACHMENT4;
        buffers_[1] = GL_COLOR_ATTACHMENT2;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        glDrawBuffers(buffer_count_, buffers_.data());
        glGenFramebuffers(2, caller_fbos_.data());
        SetCallerBindings();
        glColorMaski(6, GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    }
    void TearDown() override {
        if (context_.ready()) {
            DestroyGBufferTargets(gbuffer_, registry_);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glBindTexture(GL_TEXTURE_2D, 0);
            glDeleteFramebuffers(2, caller_fbos_.data());
        }
    }
    void SetCallerBindings() const {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, caller_fbos_[0]);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, caller_fbos_[1]);
        glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
    }
    void ExpectCallerBindingsAndMask() const {
        GLint binding = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &binding);
        EXPECT_EQ(static_cast<GLuint>(binding), caller_fbos_[0]);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &binding);
        EXPECT_EQ(static_cast<GLuint>(binding), caller_fbos_[1]);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        EXPECT_EQ(static_cast<GLuint>(binding), RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
        std::array<GLboolean, 4> mask{};
        glGetBooleani_v(GL_COLOR_WRITEMASK, 6, mask.data());
        EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    void ExpectDetached() const {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        GLint type = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                              &type);
        EXPECT_EQ(type, GL_NONE);
        for (GLint index = 0; index < buffer_count_; ++index) {
            GLint buffer = 0;
            glGetIntegerv(GL_DRAW_BUFFER0 + static_cast<GLenum>(index), &buffer);
            EXPECT_EQ(static_cast<GLenum>(buffer), buffers_[static_cast<std::size_t>(index)]);
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, caller_fbos_[0]);
    }
    AttributionContext context_;
    RenderResourceRegistry registry_;
    GBuffer gbuffer_;
    DiagnosticTargets targets_;
    DiagnosticDrawTable table_;
    std::array<GLuint, 2> caller_fbos_{};
    // Match the production snapshot's explicit bound, including trailing GL_NONE.
    std::array<GLenum, 32> buffers_{};
    GLint buffer_count_ = 0;
};
} // namespace

TEST_F(GBufferLeaseGl, UnboundAttachmentBlocksResizeUntilExplicitDetach) {
    GBufferDiagnosticCapture capture(targets_, table_);
    AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    const auto texture = targets_.texture();
    EXPECT_FALSE(targets_.reset());
    EXPECT_FALSE(targets_.ensure(true, {16, 16}, 7));
    EXPECT_EQ(targets_.texture(), texture);
    capture.detach();
    EXPECT_EQ(probe.detaches, 1u);
    EXPECT_FALSE(probe.released_before_detach);
    EXPECT_FALSE(capture.attachment_failed());
    ExpectCallerBindingsAndMask();
    ExpectDetached();
    capture.detach();
    EXPECT_EQ(probe.detaches, 1u);
    EXPECT_TRUE(targets_.ensure(true, {16, 16}, 7));
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, IncompleteFramebufferRollsBackBeforeLeaseRelease) {
    GBufferDiagnosticCapture capture(targets_, table_);
    AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
    probe.incomplete = true;
    EXPECT_FALSE(capture.attach(gbuffer_, {32, 32}));
    EXPECT_TRUE(capture.attachment_failed());
    EXPECT_EQ(probe.detaches, 1u);
    EXPECT_FALSE(probe.released_before_detach);
    Contains(table_.json(), "diagnostic_mrt_incomplete");
    ExpectCallerBindingsAndMask();
    ExpectDetached();
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, CaptureAndAttachmentScopesDetachDuringNormalAndExceptionalTeardown) {
    for (const bool exceptional : {false, true}) {
        for (const bool attachment_scope : {false, true}) {
            table_.clear();
            AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
            if (attachment_scope) {
                GBufferDiagnosticCapture capture(targets_, table_);
                try {
                    GBufferDiagnosticAttachment attachment(gbuffer_, {32, 32});
                    EXPECT_FALSE(targets_.reset());
                    if (exceptional) {
                        throw std::runtime_error("attachment unwinding");
                    }
                } catch (const std::runtime_error&) {}
                EXPECT_EQ(capture.attachment_failed(), exceptional);
            } else {
                try {
                    GBufferDiagnosticCapture capture(targets_, table_);
                    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
                    if (exceptional) {
                        throw std::runtime_error("capture unwinding");
                    }
                } catch (const std::runtime_error&) {}
            }
            EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
            EXPECT_EQ(probe.detaches, 1u);
            EXPECT_FALSE(probe.released_before_detach);
            ExpectCallerBindingsAndMask();
            ExpectDetached();
            EXPECT_TRUE(targets_.reset());
        }
    }
}

TEST_F(GBufferLeaseGl, RecreationDetachesBeforeRegistryDeletion) {
    GBufferDiagnosticCapture capture(targets_, table_);
    AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    const auto retired = RenderProbe::Framebuffer(gbuffer_);
    // An unrelated G-buffer must not release this lease.
    capture.before_destroy(GBuffer{});
    EXPECT_FALSE(targets_.reset());
    DestroyGBufferTargets(gbuffer_, registry_);
    EXPECT_EQ(probe.detaches, 1u);
    EXPECT_FALSE(probe.released_before_detach);
    EXPECT_EQ(glIsFramebuffer(retired), GL_FALSE);
    EXPECT_TRUE(capture.attachment_failed());
    CreateGBufferTargets(gbuffer_, registry_, 32, 32, true);
    SetCallerBindings();
    capture.detach();
    Contains(table_.json(), "gbuffer_recreated_during_capture");
    ExpectCallerBindingsAndMask();
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, EveryRegistryRetirementRefusesCaptureWithoutRestoringRetiredDrawBuffers) {
    for (const unsigned operation : {0u, 1u, 2u}) {
        SCOPED_TRACE(operation);
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
        if (operation == 0) {
            registry_.destroy_owned("gbuffer_fbo");
        } else if (operation == 1) {
            registry_.destroy_all_owned();
        } else {
            const std::array<RenderResourceRegistry::TargetExtent, 6> extents{
                {{"gbuffer_position", 16, 16},
                 {"gbuffer_normal", 16, 16},
                 {"gbuffer_albedo", 16, 16},
                 {"gbuffer_material", 16, 16},
                 {"gbuffer_motion", 16, 16},
                 {"gbuffer_depth", 16, 16}}};
            ASSERT_TRUE(registry_.replace_targets(extents));
        }
        // Registry operations may change bindings; detach preserves its caller's state.
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, caller_fbos_[0]);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, caller_fbos_[1]);
        glBindTexture(GL_TEXTURE_2D, 0);
        {
            AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
            capture.detach();
            EXPECT_EQ(probe.buffer_writes, 0u);
            EXPECT_EQ(probe.detaches, 0u);
        }
        EXPECT_TRUE(capture.attachment_failed());
        Contains(table_.json(), "gbuffer_retired_during_capture");
        // Checked handles already name nothing once the registry retires them. Adopt
        // whatever it still owns, so destruction releases every remaining target.
        Rhi::refresh_gbuffer(gbuffer_, registry_);
        glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
        ExpectCallerBindingsAndMask();
        EXPECT_TRUE(targets_.reset());
        DestroyGBufferTargets(gbuffer_, registry_);
        CreateGBufferTargets(gbuffer_, registry_, 32, 32);
        SetCallerBindings();
    }
}

TEST_F(GBufferLeaseGl,
       ForeignOrMissingAttachmentPreservesForeignDrawBuffersAndRestoresContextState) {
    for (const unsigned replacement : {0u, 1u, 2u}) {
        SCOPED_TRACE(replacement);
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        GLuint renderbuffer = 0;
        if (replacement == 2) {
            glGenRenderbuffers(1, &renderbuffer);
            glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 32, 32);
            glFramebufferRenderbuffer(
                GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_RENDERBUFFER, renderbuffer);
        } else {
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                                   GL_COLOR_ATTACHMENT6,
                                   GL_TEXTURE_2D,
                                   replacement == 1 ? RenderProbe::Name(gbuffer_, gbuffer_.albedo())
                                                    : 0,
                                   0);
        }
        glDrawBuffer(GL_COLOR_ATTACHMENT1);
        SetCallerBindings();
        {
            AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
            capture.detach();
            EXPECT_EQ(probe.buffer_writes, 0u);
            EXPECT_EQ(probe.detaches, 0u);
        }
        EXPECT_TRUE(capture.attachment_failed());
        Contains(table_.json(), "gbuffer_retired_during_capture");
        ExpectCallerBindingsAndMask();
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
        GLint buffer = 0, name = 0;
        glGetIntegerv(GL_DRAW_BUFFER0, &buffer);
        EXPECT_EQ(buffer, GL_COLOR_ATTACHMENT1);
        if (replacement != 0) {
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                  GL_COLOR_ATTACHMENT6,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                  &name);
            EXPECT_EQ(static_cast<GLuint>(name),
                      replacement == 2 ? renderbuffer
                                       : RenderProbe::Name(gbuffer_, gbuffer_.albedo()));
        }
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
        glDrawBuffers(buffer_count_, buffers_.data());
        SetCallerBindings();
        glDeleteRenderbuffers(1, &renderbuffer);
        EXPECT_TRUE(targets_.reset());
    }
}

TEST_F(GBufferLeaseGl, InvalidAttachmentRequestsLeaveBindingsAndStorageUntouched) {
    for (const unsigned refusal : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u}) {
        SCOPED_TRACE(refusal);
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        AttachmentProbe probe(targets_, RenderProbe::Framebuffer(gbuffer_));
        auto gbuffer = gbuffer_;
        GLuint empty_texture = 0;
        DiagnosticExtent extent{32, 32};
        if (refusal == 0) {
            gbuffer.target = {};
        } else if (refusal == 1) {
            extent.width = 0;
        } else if (refusal == 2) {
            extent.height = 16;
        } else if (refusal == 3) {
            probe.max_buffers = 6;
        } else if (refusal == 4) {
            probe.max_buffers = 33;
        } else if (refusal == 5) {
            probe.max_attachments = 6;
        } else if (refusal == 6) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                                   GL_COLOR_ATTACHMENT6,
                                   GL_TEXTURE_2D,
                                   RenderProbe::Name(gbuffer_, gbuffer_.albedo()),
                                   0);
            SetCallerBindings();
        } else if (refusal == 7) {
            gbuffer.images[0] = {};
        } else if (refusal == 8) {
            GLuint deleted = 0;
            glGenFramebuffers(1, &deleted);
            gbuffer.target = RenderProbe::Resources::import_target(registry_, "deleted", deleted);
            glDeleteFramebuffers(1, &deleted);
        } else if (refusal == 9) {
            extent.width = 16;
        } else if (refusal == 10) {
            probe.incomplete_storage = true;
        } else {
            glGenTextures(1, &empty_texture);
            glBindTexture(GL_TEXTURE_2D, empty_texture);
            gbuffer.images[0] =
                RenderProbe::Resources::import_texture(registry_, "empty", empty_texture);
            SetCallerBindings();
        }
        EXPECT_FALSE(capture.attach(gbuffer, extent));
        EXPECT_TRUE(capture.attachment_failed());
        EXPECT_EQ(targets_.texture(), 0u);
        EXPECT_EQ(probe.detaches, 0u);
        ExpectCallerBindingsAndMask();
        glDeleteTextures(1, &empty_texture);
        if (refusal == 6) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
            SetCallerBindings();
        }
    }
}

TEST_F(GBufferLeaseGl, TableOnlyAndNestedAttachmentRefuseWithoutDroppingExistingLease) {
    {
        GBufferDiagnosticCapture capture(table_);
        EXPECT_FALSE(capture.attach(gbuffer_, {32, 32}));
        Contains(table_.json(), "diagnostic_target_storage_unavailable");
    }
    table_.clear();
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    EXPECT_FALSE(capture.attach(gbuffer_, {32, 32}));
    EXPECT_FALSE(targets_.reset());
    capture.detach();
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    capture.detach();
    Contains(table_.json(), "nested_gbuffer_attachment");
    ExpectCallerBindingsAndMask();
    ExpectDetached();
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, AuthoredAttachmentUsesSixExistingOutputsAndRestoresThem) {
    DestroyGBufferTargets(gbuffer_, registry_);
    CreateGBufferTargets(gbuffer_, registry_, 32, 32, true);
    ASSERT_NE(RenderProbe::Name(gbuffer_, gbuffer_.authored()), 0u);
    SetCallerBindings();
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
    GLint buffer = 0;
    glGetIntegerv(GL_DRAW_BUFFER5, &buffer);
    EXPECT_EQ(buffer, GL_COLOR_ATTACHMENT5);
    glGetIntegerv(GL_DRAW_BUFFER6, &buffer);
    EXPECT_EQ(buffer, GL_COLOR_ATTACHMENT6);
    SetCallerBindings();
    capture.detach();
    ExpectCallerBindingsAndMask();
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
    glGetIntegerv(GL_DRAW_BUFFER5, &buffer);
    EXPECT_EQ(buffer, GL_COLOR_ATTACHMENT5);
    glGetIntegerv(GL_DRAW_BUFFER6, &buffer);
    EXPECT_EQ(buffer, GL_NONE);
    SetCallerBindings();
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, RecreationPreservesForeignAttachmentRetirementReason) {
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer_));
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                           GL_COLOR_ATTACHMENT6,
                           GL_TEXTURE_2D,
                           RenderProbe::Name(gbuffer_, gbuffer_.albedo()),
                           0);
    SetCallerBindings();
    capture.before_destroy(gbuffer_);
    capture.detach();
    EXPECT_TRUE(capture.attachment_failed());
    Contains(table_.json(), "gbuffer_retired_during_capture");
    EXPECT_EQ(table_.json().find("gbuffer_recreated_during_capture"), std::string::npos);
    ExpectCallerBindingsAndMask();
    EXPECT_TRUE(targets_.reset());
}

TEST_F(GBufferLeaseGl, RetirementReleasesLeaseEvenWhenRefusalCannotBeRecorded) {
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    capture.unsupported(std::string(1025, 'x'));
    ASSERT_TRUE(capture.refused());
    registry_.destroy_owned("gbuffer_fbo");
    capture.detach();
    EXPECT_TRUE(capture.attachment_failed());
    ExpectCallerBindingsAndMask();
    EXPECT_TRUE(targets_.reset());
}

TEST(DiagnosticAttribution, GeneratedMeshKeysAreExactBoundedAndSeparateFromAssetPaths) {
    using namespace Luminumbra::Rendering;
    DiagnosticDrawTable table;
    DiagnosticSubmission generated{.mesh_path = {},
                                   .shader_variant = "terrain_mdi",
                                   .chunk = {-2, 1, 3},
                                   .lod = 2,
                                   .ownership = DiagnosticOwnership::Live,
                                   .pass = DiagnosticPass::GBuffer,
                                   .provenance = DiagnosticProvenance::Unknown};
    DiagnosticId first{}, repeated{}, changed{}, asset{};
    ASSERT_TRUE(SubmitGenerated(table, generated, "terrain/-2/1/3/version/7", first));
    ASSERT_TRUE(SubmitGenerated(table, generated, "terrain/-2/1/3/version/7", repeated));
    ASSERT_TRUE(SubmitGenerated(table, generated, "terrain/-2/1/3/version/8", changed));
    generated.mesh_path = "terrain/-2/1/3/version/7";
    ASSERT_TRUE(table.submit(generated, asset));
    EXPECT_NE(first[0], repeated[0]);
    EXPECT_EQ(first[1], repeated[1]);
    EXPECT_NE(first[1], changed[1]);
    EXPECT_NE(first[1], asset[1]);
    EXPECT_EQ(first[2], 2u);
    EXPECT_EQ(first[3], 257u);
    const auto meshes = nlohmann::json::parse(table.json());
    EXPECT_EQ(meshes["meshes"][0]["path"], "");
    EXPECT_EQ(meshes["meshes"][0]["generated"], "terrain/-2/1/3/version/7");
    EXPECT_EQ(meshes["meshes"][0]["provenance"], DiagnosticProvenance::Unknown);
    EXPECT_TRUE(table.complete_coverage());
    const auto before = table.json();
    DiagnosticId refused{11, 12, 13, 14};
    const auto sentinel = refused;
    // Ambiguous asset/generated input, invalid keys, UTF-8 and LOD all refuse atomically.
    EXPECT_FALSE(SubmitGenerated(table, generated, "terrain/valid", refused));
    generated.mesh_path = {};
    for (const auto& key : {std::string{},
                            std::string("../escape"),
                            std::string("/absolute"),
                            std::string("a\\b"),
                            std::string(1025, 'x'),
                            std::string("\xff")}) {
        EXPECT_FALSE(SubmitGenerated(table, generated, key, refused));
    }
    generated.lod = 256;
    EXPECT_FALSE(SubmitGenerated(table, generated, "terrain/valid", refused));
    EXPECT_EQ(table.json(), before);
    EXPECT_EQ(refused, sentinel);
    generated.lod = 0;
    generated.pass = DiagnosticPass::Forward;
    ASSERT_TRUE(SubmitGenerated(table, generated, std::string(1024, 'x'), refused));
    EXPECT_EQ(refused[2], 0u);
    EXPECT_EQ(refused[3], 513u);
}

TEST(DiagnosticAttribution, ForwardAttachmentUsesTheSelectedLeaseAndPreservesDeferredStorage) {
    const auto source = TargetSources() + Read(kPass);
    Contains(source, "forward_targets == &targets");
    const auto attach = Body(source, "bool GBufferDiagnosticCapture::attach_target(");
    Contains(attach, "forward ? !state_->captured : state_->forward_captured");
    Contains(attach, "auto& targets = forward ? *state_->forward_targets : *state_->targets");
    Before(attach, "targets.ensure(true, extent, 7)", "targets.acquire_attachment_lease()");
    Before(attach, "targets.acquire_attachment_lease()", "glFramebufferTexture2D(");
    Contains(attach, "state_->attachment_lease = targets.acquire_attachment_lease()");
    EXPECT_EQ(Count(attach, "state_->attachment_lease.texture()"), 2u);
    Contains(attach, "auto forward_buffers = state_->buffers");
    Contains(attach, "forward_buffers[6] = GL_COLOR_ATTACHMENT6");
    Contains(attach, "glDrawBuffers(state_->buffer_count, forward_buffers.data())");
    Contains(attach, "state_->forward_captured = true");
    const auto forward = Body(source, "bool GBufferDiagnosticCapture::attach_forward(");
    Contains(forward, "if (!state_->forward_targets)");
    Contains(forward, "abort();");
    EXPECT_EQ(forward.find("foliage_forward_contributor_target_unavailable"), std::string::npos);
    Contains(forward, "attached(attach_target(framebuffer, color_texture, false, extent, true))");
    const auto refused = Body(source, "bool GBufferDiagnosticCapture::attached(");
    Before(refused, "if (!ok)", "abort();");
    Contains(refused, "unsupported(reason, 0, DiagnosticOwnership::Live, DiagnosticPass::Forward)");
    Contains(Body(source, "bool GBufferDiagnosticCapture::deferred_attached()"),
             "state_->framebuffer != 0 && !state_->forward");
    const auto scope =
        Body(source, "GBufferDiagnosticAttachment::GBufferDiagnosticAttachment(std::uint32_t");
    Contains(scope, "if (capture_)");
    Contains(scope, "exceptions_ = std::uncaught_exceptions()");
    Contains(scope, "capture_->attach_forward(framebuffer, color_texture, extent)");
    Contains(scope, "capture_ = nullptr");
}

TEST(DiagnosticAttribution, CurrentWriterAndFeedbackVariantsAreGuardedAndBounded) {
    const auto source = TargetSources();
    const auto current = Body(source, "void GBufferDiagnosticCapture::write_current(");
    Before(current, "if (!state_->framebuffer)", "glGetIntegerv(");
    Contains(current,
             "Rhi::Gl::program_name(entry.shader->handle()) == static_cast<GLuint>(program)");
    Contains(current, "write(*entry.shader, submission)");
    Contains(current, "diagnostic_writer_without_variant");
    const auto write = Body(source, "void GBufferDiagnosticCapture::write(");
    Contains(write, "submission.pass == (state_->forward ? DiagnosticPass::Forward");
    Contains(write, "diagnostic_contributor_pass_mismatch");
    Contains(write, "matching_pass && !state_->refused && !state_->table.submit");
    Before(write, "DiagnosticId id{}", "glProgramUniform4uiv(");
    EXPECT_EQ(write.find("throw"), std::string::npos);
    const auto variant = Body(source, "Shader* GBufferDiagnosticCapture::variant(");
    Contains(variant, "state_->variants.size() >= kMaxVariants");
    Contains(variant, "feedback_varyings.size() > 3");
    Contains(variant, "name.size() > 64");
    Contains(variant, "entry.feedback_varyings == feedback_varyings");
    Contains(variant, "shader->FragmentPath().c_str(), feedback_varyings, defines");
}

TEST_F(DiagnosticAttributionGl, ForwardLeaseProtectsOnlyItsOwnStorageAndRestoresState) {
    DiagnosticTargets forward;
    GBufferDiagnosticCapture capture(targets_, table_, &forward);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    EXPECT_TRUE(capture.deferred_attached());
    capture.detach();
    const auto deferred_texture = targets_.texture();
    const DiagnosticId sentinel{9, 8, 7, 6};
    glClearTexImage(deferred_texture, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, sentinel.data());
    SetEntryState(true);
    ASSERT_TRUE(
        capture.attach_forward(RenderProbe::Framebuffer(pass_.gbuffer()),
                               RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                               {32, 32}));
    ExpectEntryState(true);
    EXPECT_FALSE(capture.deferred_attached());
    const auto forward_texture = forward.texture();
    EXPECT_NE(forward_texture, deferred_texture);
    EXPECT_FALSE(forward.reset());
    EXPECT_FALSE(forward.ensure(false, {}));
    EXPECT_FALSE(forward.ensure(true, {16, 16}, 7));
    EXPECT_EQ(forward.texture(), forward_texture);
    DiagnosticId retained{};
    glGetTextureSubImage(deferred_texture,
                         0,
                         0,
                         0,
                         0,
                         1,
                         1,
                         1,
                         GL_RGBA_INTEGER,
                         GL_UNSIGNED_INT,
                         static_cast<GLsizei>(sizeof(retained)),
                         retained.data());
    EXPECT_EQ(retained, sentinel);
    EXPECT_TRUE(targets_.ensure(true, {16, 16}, 7));
    EXPECT_FALSE(capture.complete());
    capture.detach();
    ExpectEntryState(true);
    EXPECT_TRUE(capture.complete());
    EXPECT_TRUE(forward.reset());
}

TEST_F(DiagnosticAttributionGl, CurrentWriterClearsMismatchedIdsAndRefusesUnknownPrograms) {
    DiagnosticTargets forward;
    GBufferDiagnosticCapture capture(targets_, table_, &forward);
    auto* base = pass_.instanced_static_mesh_shader().get();
    const auto empty = table_.json();
    capture.write_current(Submission());
    EXPECT_EQ(table_.json(), empty);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(base, false);
    ASSERT_NE(shader, base);
    shader->use();
    capture.write_current(Submission());
    DiagnosticId identity{};
    const auto program = RenderProbe::Program(shader->handle());
    const auto location = glGetUniformLocation(program, "u_diagnosticIds");
    ASSERT_GE(location, 0);
    glGetUniformuiv(program, location, identity.data());
    EXPECT_NE(identity, DiagnosticId{});
    capture.detach();
    ASSERT_TRUE(
        capture.attach_forward(RenderProbe::Framebuffer(pass_.gbuffer()),
                               RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                               {32, 32}));
    // The same cached program retains a previous ID until the refused write clears it.
    EXPECT_NO_THROW(capture.write_current(Submission()));
    glGetUniformuiv(program, location, identity.data());
    EXPECT_EQ(identity, DiagnosticId{});
    EXPECT_FALSE(capture.complete());
    auto submission = Submission();
    submission.pass = DiagnosticPass::Forward;
    capture.write_current(submission);
    glGetUniformuiv(program, location, identity.data());
    EXPECT_EQ(identity[3], 513u);
    base->use();
    capture.write_current(submission);
    capture.detach();
    const auto document = nlohmann::json::parse(table_.json());
    EXPECT_EQ(document.at("draws").back().at("shader_variant"),
              "instanced_static_mesh:contributor_only");
    EXPECT_EQ(document.at("draws").back().at("pass"), DiagnosticPass::Forward);
    EXPECT_FALSE(capture.complete());
    EXPECT_TRUE(forward.reset());
    glUseProgram(0);
}

TEST_F(DiagnosticAttributionGl, ForwardAttachmentRefusalsLeaveNoLeaseOrCallerStateChange) {
    DiagnosticTargets forward;
    EXPECT_THROW((GBufferDiagnosticCapture(targets_, table_, &targets_)), std::invalid_argument);
    // Each refused case starts with a fresh scope and draw table.
    for (unsigned failure = 0; failure < 7; ++failure) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_, failure == 0 ? nullptr : &forward);
        if (failure != 1) {
            ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
            if (failure != 2) {
                capture.detach();
            }
        }
        const auto framebuffer = RenderProbe::Framebuffer(pass_.gbuffer());
        const auto texture = RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position());
        if (failure == 3) {
            ASSERT_TRUE(capture.attach_forward(framebuffer, texture, {32, 32}));
        }
        if (failure == 6) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
            glFramebufferTexture2D(
                GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, texture, 0);
        }
        SetEntryState(false);
        EXPECT_FALSE(capture.attach_forward(failure == 4 ? 0 : framebuffer,
                                            texture,
                                            failure == 5 ? DiagnosticExtent{16, 32}
                                                         : DiagnosticExtent{32, 32}));
        ExpectEntryState(false);
        EXPECT_FALSE(capture.complete());
        capture.detach();
        EXPECT_TRUE(forward.reset());
        if (failure == 6) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
        }
    }
}

TEST_F(DiagnosticAttributionGl, FeedbackSignatureBoundsRefuseBeforeCompilation) {
    for (const auto& names : {std::vector<std::string>(4, "gl_Position"),
                              std::vector<std::string>{std::string(65, 'x')}}) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        auto* base = pass_.instanced_static_mesh_shader().get();
        EXPECT_EQ(capture.variant(base, false, names), base);
        const auto document = nlohmann::json::parse(table_.json());
        EXPECT_EQ(document.at("draws").back().at("shader_variant"),
                  "diagnostic_shader_variant_limit");
        capture.detach();
        EXPECT_FALSE(capture.complete());
    }
}

TEST_F(DiagnosticAttributionGl,
       ForwardAttachmentScopeReleasesDuringExceptionAndCaptureDestruction) {
    DiagnosticTargets forward;
    for (const bool exceptional : {false, true}) {
        table_.clear();
        {
            GBufferDiagnosticCapture capture(targets_, table_, &forward);
            ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
            capture.detach();
            SetEntryState(true);
            if (exceptional) {
                EXPECT_THROW(
                    {
                        GBufferDiagnosticAttachment attachment(
                            RenderProbe::Framebuffer(pass_.gbuffer()),
                            RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                            {32, 32});
                        EXPECT_FALSE(forward.reset());
                        throw std::runtime_error("contributor failure");
                    },
                    std::runtime_error);
                EXPECT_FALSE(capture.complete());
                EXPECT_TRUE(forward.reset());
            } else {
                ASSERT_TRUE(capture.attach_forward(
                    RenderProbe::Framebuffer(pass_.gbuffer()),
                    RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                    {32, 32}));
                EXPECT_FALSE(forward.reset());
            }
        }
        ExpectEntryState(true);
        EXPECT_TRUE(forward.reset());
    }
}

TEST(DiagnosticAttribution, GeneratedMeshRegistrationValidatesBeforeMutatingTheRegistry) {
    const auto table = Read("src/luminumbra_client/rendering/DiagnosticDrawTable.h");
    Contains(table, "std::string_view generated_mesh{}");
    Contains(table, "submission.generated_mesh.size() > 1024");
    Contains(table, "!submission.mesh_path.empty() || !valid_path(submission.generated_mesh)");
    Contains(table, "submission.mesh_path.empty() && submission.generated_mesh.empty()");
    Contains(table, "submission.generated_mesh.empty() ? \":asset:\" : \":generated:\"");
    Contains(table, "mesh[\"generated\"] = submission.generated_mesh");
    Before(table, "mesh_json = mesh.dump()", "mesh_ids_.emplace(");
    Before(table, "added > max_json_bytes - json_bytes_", "mesh_ids_.emplace(");
}

TEST_F(DiagnosticAttributionGl, FeedbackSignaturesSelectDistinctCachedPrograms) {
    DiagnosticTargets forward;
    GBufferDiagnosticCapture capture(targets_, table_, &forward);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* base = pass_.instanced_static_mesh_shader().get();
    auto* plain = capture.variant(base, false);
    auto* feedback = capture.variant(base, false, {"gl_Position"});
    ASSERT_NE(plain, base);
    ASSERT_NE(feedback, base);
    EXPECT_NE(plain, feedback);
    EXPECT_EQ(capture.variant(base, false, {"gl_Position"}), feedback);
    EXPECT_EQ(capture.variant(base, false), plain);
    capture.detach();
    ASSERT_TRUE(
        capture.attach_forward(RenderProbe::Framebuffer(pass_.gbuffer()),
                               RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                               {32, 32}));
    EXPECT_EQ(capture.variant(base, false, {"missing_output"}), base);
    const auto document = nlohmann::json::parse(table_.json());
    EXPECT_EQ(document.at("draws").back().at("shader_variant"),
              "diagnostic_shader_variant_unavailable");
    EXPECT_EQ(document.at("draws").back().at("pass"), DiagnosticPass::Forward);
    EXPECT_EQ(capture.variant(nullptr, false), nullptr);
    const auto unavailable = nlohmann::json::parse(table_.json());
    EXPECT_EQ(unavailable.at("draws").back().at("shader_variant"),
              "diagnostic_base_shader_unavailable");
    EXPECT_EQ(unavailable.at("draws").back().at("pass"), DiagnosticPass::Forward);
    capture.detach();
    EXPECT_FALSE(capture.complete());
}

TEST_F(GBufferLeaseGl, ForwardRollbackRetainsSelectedLeaseUntilCallerRestoration) {
    DiagnosticTargets forward;
    GBufferDiagnosticCapture capture(targets_, table_, &forward);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    capture.detach();
    AttachmentProbe probe(forward, RenderProbe::Framebuffer(gbuffer_));
    probe.incomplete = true;
    EXPECT_FALSE(capture.attach_forward(RenderProbe::Framebuffer(gbuffer_),
                                        RenderProbe::Name(gbuffer_, gbuffer_.position()),
                                        {32, 32}));
    EXPECT_TRUE(capture.attachment_failed());
    EXPECT_EQ(probe.detaches, 1u);
    EXPECT_FALSE(probe.released_before_detach);
    Contains(table_.json(), "diagnostic_mrt_incomplete");
    ExpectCallerBindingsAndMask();
    ExpectDetached();
    EXPECT_TRUE(forward.reset());
}

TEST_F(GBufferLeaseGl, ForwardRegistryRetirementReleasesSelectedLeaseAndKeepsFailureSticky) {
    DiagnosticTargets forward;
    GBufferDiagnosticCapture capture(targets_, table_, &forward);
    ASSERT_TRUE(capture.attach(gbuffer_, {32, 32}));
    capture.detach();
    ASSERT_TRUE(capture.attach_forward(RenderProbe::Framebuffer(gbuffer_),
                                       RenderProbe::Name(gbuffer_, gbuffer_.position()),
                                       {32, 32}));
    AttachmentProbe probe(forward, RenderProbe::Framebuffer(gbuffer_));
    registry_.destroy_owned("gbuffer_fbo");
    capture.detach();
    EXPECT_EQ(probe.detaches, 0u);
    EXPECT_EQ(probe.buffer_writes, 0u);
    EXPECT_TRUE(capture.attachment_failed());
    Contains(table_.json(), "gbuffer_retired_during_capture");
    ExpectCallerBindingsAndMask();
    EXPECT_TRUE(forward.reset());
    EXPECT_EQ(nlohmann::json::parse(table_.json()).at("draws").back().at("pass"),
              DiagnosticPass::Forward);
    table_.clear();
    EXPECT_FALSE(capture.complete());
}

TEST(DiagnosticAttribution, AuthoredSurfacesAttributeImmutableMeshesAtTheOriginalDraw) {
    const auto source = Read("src/luminumbra_client/rendering/passes/StaticDrawPass.cpp");
    const auto render = Body(source, "StaticDrawStats StaticDrawPass::Render(");
    Contains(render, "capture && !capture->deferred_attached()");
    Contains(render, "Shader* selected_shader = &impl.shader;");
    Contains(render, "selected_shader = capture->variant(selected_shader, false)");
    EXPECT_LT(render.find("if (capture)"), render.find("capture->variant("));
    Contains(render, "const auto& identity = draw.mesh->identity");
    Contains(render, "constexpr std::string_view mesh_prefix = \"authored/\"");
    Contains(render, "identity.empty() || identity.size() > (1024 - mesh_prefix.size()) / 2");
    Contains(render, "authored_static_surface");
    const auto unsupported = Body(render, "if (identity.empty()");
    Contains(unsupported, "capture->unsupported(\"authored_static_surface\")");
    Contains(unsupported, "capture->clear_current_identity()");
    EXPECT_EQ(unsupported.find("throw"), std::string::npos);
    Contains(render, "mesh_key.assign(mesh_prefix)");
    Contains(render, "mesh_key.reserve(1024)");
    Contains(render, "mesh_key += digits[byte >> 4]");
    Contains(render, "mesh_key += digits[byte & 15]");
    Contains(render, ".generated_mesh = mesh_key");
    Contains(render, ".provenance = DiagnosticProvenance::Mesh");
    Contains(render, ".shader_variant = \"static_asset\"");
    Contains(render, ".lod = 0");
    Contains(render, ".ownership = DiagnosticOwnership::Live");
    EXPECT_LT(render.find("identity.empty()"), render.find("mesh_key.reserve("));
    Contains(render, "Rhi::StaticIdentity(write_deferred)");
    Contains(render, "stats.glass.write_identity");
    Contains(render, ".shader_variant = \"glass_oit\"");
    EXPECT_LT(render.find("capture->write("), render.find("Rhi::StaticIdentity(write_deferred)"));
    Contains(render, "current_device().graphics().draw_static(batch)");
    const auto adapter = Read("src/luminumbra_client/rendering/rhi/gl/StaticDraw.cpp");
    const auto submit = Body(adapter, "void submit(");
    Before(submit, "batch.write_identity(draw)", "glDrawElements,");
    EXPECT_EQ(Count(adapter, "glDrawElements,"), 1u);
    const auto fragment = Read("res/shaders/static_asset.frag");
    // Includes specular AA roughness widening, finish glow bloom threshold, authored variation
    // uniform, story state, baked wear path, the brushed finish isotropic fallback at UV poles,
    // settled snow, and TAAU current/previous view-projection motion vectors.
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(fragment)), 0xb2f7a5d80a429155ull);
    Contains(fragment,
             "#ifdef LUMIN_DIAG_IDS\nlayout (location = 6) out uvec4 gDiagnosticIds;\n"
             "uniform uvec4 u_diagnosticIds;\n#endif");
    Contains(fragment, "#ifdef LUMIN_DIAG_IDS\n    gDiagnosticIds = u_diagnosticIds;\n#endif");
    EXPECT_LT(fragment.find("discard;"), fragment.find("gDiagnosticIds ="));
    EXPECT_EQ(Count(fragment, "gDiagnosticIds ="), 1u);
}

TEST(DiagnosticAttribution, LadderConsumesExactPreparedMetadataAtTheBackendDraw) {
    const auto identity = Read("src/luminumbra_client/rendering/FarWorldSelection.h");
    Contains(identity, "World::FarBuildIdentity diagnostic_identity{}");
    Contains(identity, "std::array<std::int64_t, 2> diagnostic_span{}");
    Contains(identity, "std::uint64_t diagnostic_water_indices = 0");
    Contains(identity, "class FarWorldDiagnosticDraw");
    const auto renderer = Read("src/luminumbra_client/rendering/FarWorldRenderer.cpp");
    const auto make = Body(renderer, "bool MakeFarWorldDrawCommand(");
    Contains(make, "candidate.diagnostic_identity = record.identity");
    Contains(make,
             "candidate.diagnostic_span = {record.request.span.min_y, record.request.span.max_y}");
    Contains(make, "candidate.diagnostic_water_indices = record.water_indices");
    Contains(renderer, "MakeFarWorldDrawCommand(");
    const auto handoff = Read("src/luminumbra_client/rendering/FarWorldHandoffRenderer.cpp");
    Contains(handoff, "!MakeFarWorldDrawCommand(");
    Contains(handoff, "record, c.camera, allocation->index_count(), command)");
    const auto pass = Read(kPass);
    const auto chunks = Body(pass, "void GBufferPass::geometry_pass_chunks(");
    Contains(chunks, "FarWorldDiagnosticDraw diagnostic_draw(capture, shader)");
    Before(chunks, "shader->use();", "FarWorldDiagnosticDraw diagnostic_draw(");
    Contains(chunks, "diagnostic_draw.prepare(command)");
    EXPECT_LT(chunks.find("if (!uniforms.Prepare(command))"),
              chunks.find("diagnostic_draw.prepare(command)"));
    const auto targets = Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp");
    const auto prepare = Body(targets, "void FarWorldDiagnosticDraw::prepare(");
    Contains(prepare, "prepared_ = capture_ && capture_->deferred_attached()");
    Contains(prepare, "command_ = command");
    const auto write = Body(targets, "bool FarWorldDiagnosticDraw::Write(");
    Contains(write, "if (!capture || !capture->deferred_attached())");
    Contains(write, "if (!draw || draw->capture_ != capture)");
    Contains(write, "std::exchange(draw->prepared_, false)");
    Contains(write, "!prepared || index_count != command.index_count || index_count <= 0");
    Contains(write, "identity.key.tier < 1 || identity.key.tier > World::kFarTierCount");
    Contains(write, "command.diagnostic_span[0] >= command.diagnostic_span[1]");
    Contains(write, "ladder_backend_identity_unavailable");
    Contains(write, "catch (...)");
    Contains(write, "capture->abort();");
    Contains(write, ".lod = identity.key.tier");
    Contains(write, ".ownership = DiagnosticOwnership::LadderFar");
    Contains(write, ".chunk = command.origin_chunk");
    Contains(write, ".generated_mesh = mesh_key");
    for (const auto* field : {"identity.key.tx",
                              "identity.key.tz",
                              "identity.world_epoch",
                              "identity.content_hash",
                              "identity.cave_policy",
                              "identity.bake_generation",
                              "identity.span_generation",
                              "command.diagnostic_span[0]",
                              "command.diagnostic_span[1]"}) {
        Contains(write, std::string("std::to_string(") + field + ")");
    }
    Contains(write, "command.diagnostic_water_indices == 0");
    Contains(write, "? DiagnosticProvenance::Sdf");
    Contains(write, ": DiagnosticProvenance::Unknown");
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                           "bool FarVolumeGlDriver::DrawIndexed(");
    Contains(draw, "success = FarWorldDiagnosticDraw::Write(index_count)");
    EXPECT_LT(draw.find("GBufferDiagnosticCapture::Current()"),
              draw.find("FarWorldDiagnosticDraw::Write("));
    EXPECT_LT(draw.find("FarWorldDiagnosticDraw::Write("), draw.find("glDrawElements,"));
    EXPECT_LT(draw.find("glDrawElements,"), draw.find("bindings.Restore();"));
    EXPECT_EQ(Count(draw, "glDrawElements,"), 1u);
}

TEST(DiagnosticAttribution, LadderBackendFailuresInvalidateCaptureOnEveryReturn) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                           "bool FarVolumeGlDriver::DrawIndexed(");
    Contains(draw, "~DiagnosticDrawResult()");
    Contains(draw, "!submitted && capture && capture->deferred_attached()");
    Contains(draw, "capture->abort()");
    Contains(draw, "if (success && diagnostic.capture)");
    Contains(draw, "diagnostic.submitted = success && restored");
    Contains(draw, "return diagnostic.submitted");
    EXPECT_LT(draw.find("diagnostic{GBufferDiagnosticCapture::Current()}"),
              draw.find("if (index_count <= 0"));
    EXPECT_LT(draw.find("bindings.Restore();"), draw.find("diagnostic.submitted ="));
}

TEST(DiagnosticAttribution, OwnedLadderDrawPreservesCaptureWithoutQueries) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                           "bool FarVolumeGlDriver::DrawOwnedTile(");
    Contains(draw, "~DiagnosticDrawResult()");
    Contains(draw, "!submitted && capture && capture->deferred_attached()");
    Contains(draw, "capture->abort()");
    Contains(draw, "if (!ownership_bound_ || index_count <= 0 || !vao || !vbo || !ebo");
    Contains(draw, "!ValidContext()");
    Contains(draw, "!glBindVertexArray || !glBindBufferBase");
    Contains(draw, "if (diagnostic.capture) {");
    Contains(draw, "success = FarWorldDiagnosticDraw::Write(index_count)");
    Contains(draw, "if (success) {");
    Contains(draw, "diagnostic.submitted = success");
    Contains(draw, "return diagnostic.submitted");
    EXPECT_LT(draw.find("diagnostic{GBufferDiagnosticCapture::Current()}"),
              draw.find("if (!ownership_bound_"));
    EXPECT_LT(draw.find("glBindVertexArray(vao)"),
              draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, vbo)"));
    EXPECT_LT(draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, vbo)"),
              draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, ebo)"));
    EXPECT_LT(draw.find("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, ebo)"),
              draw.find("FarWorldDiagnosticDraw::Write(index_count)"));
    EXPECT_LT(draw.find("FarWorldDiagnosticDraw::Write(index_count)"),
              draw.find("glDrawElements,"));
    EXPECT_EQ(Count(draw, "glDrawElements,"), 1u);
    Contains(draw, "static_cast<GLenum>(GL_TRIANGLES),");
    Contains(draw, "static_cast<GLsizei>(index_count),");
    Contains(draw, "static_cast<GLenum>(GL_UNSIGNED_INT),");
    Contains(draw, "nullptr);");
    EXPECT_EQ(draw.find("glGet"), std::string::npos);
    EXPECT_EQ(draw.find("glIsEnabled"), std::string::npos);
    EXPECT_EQ(Count(draw, "HasError()"), 0u);
    EXPECT_LT(draw.find("glDrawElements,"), draw.find("diagnostic.submitted = success"));
}

TEST(DiagnosticAttribution, OwnedLadderAdapterValidatesBeforeBypassingLegacyDraw) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/FarVolumeGpuBackend.cpp"),
                           "bool DrawFarVolumeGpu(");
    Contains(draw, "allocation->index_count() <= 0 || !driver.ValidContext()");
    EXPECT_LT(draw.find("allocation->index_count() <= 0"),
              draw.find("if (driver.SubmissionStateOwned())"));
    EXPECT_LT(draw.find("return driver.DrawOwnedTile("), draw.find("if (driver.HasError())"));
    EXPECT_LT(draw.find("if (driver.HasError())"), draw.find("driver.GetVertexArrayBinding("));
}

TEST(DiagnosticAttribution, OwnedLadderSubmissionRestoresIndexedRangesAndVaoOnce) {
    const auto source = Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp");
    const auto bind = Body(source, "bool FarVolumeGlDriver::BindLiveOwnership(");
    Contains(bind, "glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao_)");
    Contains(bind, "glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5 + i, &binding.buffer)");
    Contains(bind, "glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 5 + i, &start)");
    Contains(bind, "glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 5 + i, &size)");
    EXPECT_LT(bind.find("binding.size ="), bind.find("ownership_bound_ = true"));
    const auto unbind = Body(source, "void FarVolumeGlDriver::UnbindLiveOwnership(");
    Contains(unbind, "if (!ownership_bound_)");
    Contains(unbind, "if (!ValidContext())");
    Contains(unbind, "std::terminate()");
    Contains(unbind, "if (binding.buffer && binding.size > 0)");
    Contains(unbind, "static_cast<GLintptr>(binding.start)");
    Contains(unbind, "static_cast<GLsizeiptr>(binding.size)");
    Contains(
        unbind,
        "glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5 + i, static_cast<GLuint>(binding.buffer))");
    EXPECT_LT(
        unbind.find("const auto& binding = saved_tile_bindings_[i]"),
        unbind.find("glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(saved_ssbo_))"));
    Contains(unbind, "glBindVertexArray(static_cast<GLuint>(saved_vao_))");
    EXPECT_EQ(Count(unbind, "HasError()"), 1u);
    EXPECT_LT(unbind.find("glBindVertexArray("), unbind.find("HasError()"));
    Contains(unbind, "drained < kMaxDrainedGlErrors && HasError(); ++drained");
    Contains(unbind, "++drained_errors_");
    Before(unbind, "++drained_errors_", "capture->abort()");
    const auto header = Read("src/luminumbra_client/rendering/rhi/gl/FarVolumeGlBackend.h");
    Contains(header, "std::uint32_t drained_errors_ = 0;");
    Contains(header, "std::uint32_t TakeDrainedErrorCount() noexcept override;");
    const auto take = Body(source, "std::uint32_t FarVolumeGlDriver::TakeDrainedErrorCount(");
    Contains(take, "return std::exchange(drained_errors_, 0)");
    for (const auto& [path, signature] :
         {std::pair{"src/luminumbra_client/rendering/FarWorldRenderer.cpp",
                    "FarWorldSubmitStats FarWorldRenderer::Submit("},
          std::pair{"src/luminumbra_client/rendering/FarWorldHandoffRenderer.cpp",
                    "FarWorldSubmitStats FarWorldHandoffRenderer::Submit("}}) {
        const auto submit = Body(Read(path), signature);
        const auto finish = Body(submit, "const auto finish_submission =");
        EXPECT_LT(finish.find("driver_->UnbindLiveOwnership()"),
                  finish.find("driver_->TakeDrainedErrorCount()"));
        Contains(finish, "if (!failed && drained_errors == 0)");
        Contains(finish, "stats.refused += std::max(stats.draws, std::size_t{1})");
        Contains(finish, "stats.draws = 0");
        Contains(finish, "stats.indices = 0");
        Contains(finish, "stats.water_indices = 0");
        Contains(finish, "terrain_coverage_.Clear()");
        Contains(finish, "LUMINUMBRA_CORE_WARN(");
        Before(submit, "Visit", "finish_submission(!context.batch.Finish())");
        EXPECT_LT(submit.find("finish_submission(!context.batch.Finish())"),
                  submit.rfind("return stats"));
        Contains(submit, "finish_submission(true)");
    }
}

TEST(DiagnosticAttribution, ProceduralStaticsRetainResolvedKeysAndFallbackLods) {
    const auto draw = Body(Read(kPass), "void GBufferPass::geometry_pass_static_meshes(");
    Contains(draw, "generated && !identity_path_unrecordable");
    Contains(draw, "? \"procedural/\" + batch.drawPath.substr(10)");
    Contains(WithoutWhitespace(draw),
             ".mesh_path=unattributed||generated?std::string_view{}:batch.drawPath,");
    Contains(draw, ": DiagnosticProvenance::Mesh");
    Contains(draw, ".generated_mesh = generated_key");
    Contains(draw, "batch.drawPath == LodMeshPath(batch.basePath, level)");
    Contains(draw, ".lod = resolved_lod");
    EXPECT_LT(draw.find("batch.drawPath.size() > 1024"), draw.find("batch.drawPath.substr(10)"));
    EXPECT_EQ(draw.find("generated ? DiagnosticProvenance::Unsupported"), std::string::npos);
    using namespace Luminumbra::Rendering;
    DiagnosticDrawTable table;
    DiagnosticSubmission submission{.mesh_path = {},
                                    .shader_variant = "instanced_static_mesh",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::GBuffer,
                                    .provenance = DiagnosticProvenance::Mesh};
    DiagnosticId base{}, repeated{}, lod{};
    ASSERT_TRUE(SubmitGenerated(table, submission, "procedural/tree_2_leaf", base));
    ASSERT_TRUE(SubmitGenerated(table, submission, "procedural/tree_2_leaf", repeated));
    submission.lod = 2;
    ASSERT_TRUE(SubmitGenerated(table, submission, "procedural/tree_2_leaf.lod2", lod));
    EXPECT_EQ(base[1], repeated[1]);
    EXPECT_NE(base[0], repeated[0]);
    EXPECT_NE(base[1], lod[1]);
    EXPECT_EQ(base[2], 0u);
    EXPECT_EQ(lod[2], 2u);
    EXPECT_TRUE(table.complete_coverage());
    const auto before = table.json();
    EXPECT_FALSE(SubmitGenerated(table, submission, "procedural/../invalid", lod));
    EXPECT_EQ(table.json(), before);
}

TEST(DiagnosticAttribution, LegacyTerrainAndWaterResolveResidentGenerationsSeparately) {
    const auto source = Read("src/luminumbra_client/rendering/FarLodSystem.cpp");
    Contains(source,
             "outcome.terrain_has_sdf = !assembly.bricks.empty() || !tile.sdf_bricks.empty()");
    Contains(source, "result.terrain_has_sdf = outcome.terrain_has_sdf");
    Contains(source, "region.terrain_has_sdf = result.terrain_has_sdf");
    Contains(source, "region.diagnostic_generation = {result.epoch,");
    Contains(source, "result.capture_epoch,");
    Contains(source, "result.params_hash,");
    Contains(source, "result.region_authority_revision}");
    const auto draw = Body(source, "void FarLodSystem::draw_gbuffer(");
    Contains(draw, "\"legacy/terrain/\"");
    Contains(draw, "\"legacy/water/\"");
    Contains(draw, ".provenance = region.terrain_has_sdf");
    Contains(draw, "? DiagnosticProvenance::Unknown");
    Contains(draw, ": DiagnosticProvenance::Heightfield");
    Contains(draw, ".provenance = DiagnosticProvenance::Mesh");
    EXPECT_EQ(Count(draw, ".generated_mesh = mesh_key"), 2u);
    EXPECT_EQ(Count(draw, ".lod = static_cast<std::uint32_t>(region.tier)"), 2u);
    EXPECT_EQ(Count(draw, ".ownership = DiagnosticOwnership::LegacyFar"), 2u);
    EXPECT_EQ(Count(draw, "std::to_string(region.rx)"), 2u);
    EXPECT_EQ(Count(draw, "std::to_string(region.rz)"), 2u);
    for (const auto* field : {"generation[0]", "generation[1]", "generation[2]", "generation[3]"}) {
        EXPECT_EQ(Count(draw, std::string("std::to_string(") + field + ")"), 2u);
    }
    EXPECT_EQ(draw.find("DiagnosticProvenance::Unsupported"), std::string::npos);
    EXPECT_EQ(Count(draw, "pass.draw("), 2u);
    const auto adapter = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                              "void FarRegionPass::draw(");
    Before(adapter, "bind_far_region(", "identity(");
    Before(adapter, "identity(", "AttributedGl::Submit(glDrawElements,");
}

TEST(DiagnosticAttribution, LadderMetadataWithoutAttachmentDoesNotSubmitOrConsumeIdentities) {
    DiagnosticDrawTable table;
    GBufferDiagnosticCapture capture(table);
    FarWorldDiagnosticDraw diagnostic_draw(&capture);
    FarWorldDrawCommand command;
    command.index_count = 3;
    command.diagnostic_identity.key.tier = 1;
    command.diagnostic_span = {-32, 64};
    const auto before = table.json();
    diagnostic_draw.prepare(command);
    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(0));
    EXPECT_EQ(table.json(), before);
    EXPECT_FALSE(capture.attachment_failed());
    EXPECT_FALSE(capture.complete());
}

TEST_F(DiagnosticAttributionGl, LadderRefusalsConsumeMetadataAndKeepFailureSticky) {
    for (unsigned failure = 0; failure < 9; ++failure) {
        SCOPED_TRACE(failure);
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        FarWorldDiagnosticDraw diagnostic_draw(&capture);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        auto* shader = capture.variant(pass_.geometry_shader(FarWorldMode::Ladder).get(), true);
        ASSERT_NE(shader, nullptr);
        ASSERT_TRUE(shader->IsValid());
        shader->use();
        FarWorldDrawCommand command;
        command.index_count = 3;
        command.diagnostic_identity.key.tier = 1;
        command.diagnostic_span = {-32, 64};
        std::int32_t count = 3;
        switch (failure) {
            case 1:
                count = 0;
                command.index_count = 0;
                break;
            case 2:
                count = -3;
                command.index_count = -3;
                break;
            case 3:
                count = 6;
                break;
            case 4:
                command.diagnostic_identity.key.tier = 0;
                break;
            case 5:
                command.diagnostic_identity.key.tier =
                    static_cast<std::uint8_t>(Luminumbra::World::kFarTierCount + 1);
                break;
            case 6:
                command.diagnostic_span = {64, 64};
                break;
            case 7:
                command.diagnostic_span = {64, -32};
                break;
            default:
                break;
        }
        if (failure != 0) {
            diagnostic_draw.prepare(command);
        }
        if (failure == 8) {
            ASSERT_TRUE(FarWorldDiagnosticDraw::Write(count));
        }
        EXPECT_FALSE(FarWorldDiagnosticDraw::Write(count));
        EXPECT_FALSE(FarWorldDiagnosticDraw::Write(3));
        capture.detach();
        EXPECT_TRUE(capture.attachment_failed());
        EXPECT_FALSE(capture.complete());
        const auto document = nlohmann::json::parse(table_.json());
        const auto& refused = document.at("draws").back();
        EXPECT_EQ(refused.at("shader_variant"), "ladder_backend_identity_unavailable");
        EXPECT_EQ(refused.at("ownership"), DiagnosticOwnership::LadderFar);
        EXPECT_EQ(refused.at("pass"), DiagnosticPass::GBuffer);
        table_.clear();
        EXPECT_FALSE(capture.complete());
    }
}

TEST_F(DiagnosticAttributionGl, LadderKeysSeparateEveryResidentGenerationAndMixedWater) {
    GBufferDiagnosticCapture capture(targets_, table_);
    FarWorldDiagnosticDraw diagnostic_draw(&capture);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(pass_.geometry_shader(FarWorldMode::Ladder).get(), true);
    ASSERT_NE(shader, nullptr);
    ASSERT_TRUE(shader->IsValid());
    shader->use();
    FarWorldDrawCommand original;
    original.index_count = 3;
    original.diagnostic_identity = {.world_epoch = 1,
                                    .content_hash = 2,
                                    .cave_policy = 1,
                                    .key = {.tier = 1, .tx = -4, .tz = 7},
                                    .bake_generation = 3,
                                    .span_generation = 4};
    original.diagnostic_span = {-32, 64};
    original.origin_chunk = {16, -2, 32};
    for (unsigned field = 0; field < 12; ++field) {
        auto command = original;
        auto& identity = command.diagnostic_identity;
        switch (field) {
            case 1:
                identity.key.tier = static_cast<std::uint8_t>(Luminumbra::World::kFarTierCount);
                break;
            case 2:
                ++identity.key.tx;
                break;
            case 3:
                ++identity.key.tz;
                break;
            case 4:
                ++identity.world_epoch;
                break;
            case 5:
                ++identity.content_hash;
                break;
            case 6:
                ++identity.cave_policy;
                break;
            case 7:
                ++identity.bake_generation;
                break;
            case 8:
                ++identity.span_generation;
                break;
            case 9:
                --command.diagnostic_span[0];
                break;
            case 10:
                ++command.diagnostic_span[1];
                break;
            case 11:
                command.diagnostic_water_indices = 3;
                break;
            default:
                break;
        }
        diagnostic_draw.prepare(command);
        EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    }
    diagnostic_draw.prepare(original);
    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    capture.detach();
    EXPECT_TRUE(capture.complete());
    const auto document = nlohmann::json::parse(table_.json());
    ASSERT_EQ(document.at("meshes").size(), 12u);
    const auto& draws = document.at("draws");
    ASSERT_EQ(draws.size(), 13u);
    EXPECT_EQ(draws.front().at("mesh"), draws.back().at("mesh"));
    EXPECT_NE(draws.front().at("id"), draws.back().at("id"));
    EXPECT_EQ(draws.front().at("chunk"), original.origin_chunk);
    EXPECT_EQ(draws.at(1).at("lod"), Luminumbra::World::kFarTierCount);
    EXPECT_EQ(document.at("meshes").front().at("provenance"), DiagnosticProvenance::Sdf);
    EXPECT_EQ(document.at("meshes").back().at("provenance"), DiagnosticProvenance::Unknown);
    EXPECT_EQ(document.at("meshes").front().at("generated"),
              "ladder/1/-4/7/epoch/1/content/2/caves/1/bake/3/span/4/-32/64");
}

TEST_F(DiagnosticAttributionGl, LadderUnrecognizedCurrentProgramCannotClaimCoverage) {
    GBufferDiagnosticCapture capture(targets_, table_);
    FarWorldDiagnosticDraw diagnostic_draw(&capture);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    pass_.geometry_shader(FarWorldMode::Ladder)->use();
    FarWorldDrawCommand command;
    command.index_count = 3;
    command.diagnostic_identity.key.tier = 1;
    command.diagnostic_span = {-32, 64};
    diagnostic_draw.prepare(command);
    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    capture.detach();
    EXPECT_TRUE(capture.attachment_failed());
    EXPECT_FALSE(capture.complete());
    Contains(table_.json(), "diagnostic_writer_without_variant");
}

TEST_F(DiagnosticAttributionGl, MissingAndUnrelatedLadderScopesCannotReusePreparedMetadata) {
    for (const bool unrelated : {false, true}) {
        table_.clear();
        GBufferDiagnosticCapture capture(targets_, table_);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        if (unrelated) {
            FarWorldDiagnosticDraw diagnostic_draw(nullptr);
            EXPECT_FALSE(FarWorldDiagnosticDraw::Write(3));
        } else {
            {
                FarWorldDiagnosticDraw diagnostic_draw(&capture);
                FarWorldDrawCommand command;
                command.index_count = 3;
                command.diagnostic_identity.key.tier = 1;
                command.diagnostic_span = {-32, 64};
                diagnostic_draw.prepare(command);
            }
            EXPECT_FALSE(FarWorldDiagnosticDraw::Write(3));
        }
        capture.detach();
        EXPECT_TRUE(capture.attachment_failed());
        EXPECT_FALSE(capture.complete());
        Contains(table_.json(), "ladder_backend_identity_unavailable");
    }
}

TEST_F(DiagnosticAttributionGl, NestedLadderSubmissionRestoresTheOuterPreparedCommand) {
    GBufferDiagnosticCapture capture(targets_, table_);
    ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
    auto* shader = capture.variant(pass_.geometry_shader(FarWorldMode::Ladder).get(), true);
    ASSERT_NE(shader, nullptr);
    ASSERT_TRUE(shader->IsValid());
    shader->use();
    FarWorldDrawCommand command;
    command.index_count = 3;
    command.diagnostic_identity.key.tier = 1;
    command.diagnostic_span = {-32, 64};
    FarWorldDiagnosticDraw outer(&capture);
    outer.prepare(command);
    {
        FarWorldDiagnosticDraw inner(&capture);
        command.diagnostic_identity.key.tier = 2;
        inner.prepare(command);
        EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    }
    EXPECT_TRUE(FarWorldDiagnosticDraw::Write(3));
    capture.detach();
    EXPECT_TRUE(capture.complete());
    const auto document = nlohmann::json::parse(table_.json());
    const auto& draws = document.at("draws");
    ASSERT_EQ(draws.size(), 2u);
    EXPECT_EQ(draws.front().at("lod"), 2u);
    EXPECT_EQ(draws.back().at("lod"), 1u);
    EXPECT_NE(draws.front().at("mesh"), draws.back().at("mesh"));
}

TEST(DiagnosticAttribution, PlantBatchWritesItsUploadedIdentityAtTheOriginalSubmission) {
    const auto source = Read("src/luminumbra_client/rendering/passes/PlantProcgenPass.cpp");
    const auto draw = Body(source, "void PlantProcgenPass::execute(");
    Contains(draw, "if (!m_enabled || index_count() == 0)");
    Contains(draw, "if (!m_shader || !m_shader->IsValid())");
    const auto setup =
        Body(Read("src/luminumbra_client/rendering/rhi/gl/PlantDraw.cpp"), "PlantDraw::prepare(");
    Contains(setup, "Gl::Resources::inherited_target(registry, ctx.registry)");
    Contains(setup, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME");
    Contains(setup, "buffer.images[0] = Gl::Resources::import_texture(");
    Contains(setup, "diagnostic_attachment.emplace(buffer,");
    Contains(setup, "IndexedRange{count_}");
    Contains(draw, "draw_shader = capture->variant(draw_shader, false)");
    Contains(draw, "if (draw_shader != m_shader.get())");
    Contains(draw, "draw_shader->setMat4(\"projection\", projection)");
    Contains(draw, "m_shader->setMat4(\"projection\", projection)");
    Contains(draw, "std::to_string(signature())");
    Contains(draw, "std::to_string(index_count())");
    Contains(draw, ".shader_variant = \"plant_procgen\"");
    Contains(draw, ".pass = DiagnosticPass::GBuffer");
    Contains(draw, ".provenance = DiagnosticProvenance::Mesh");
    Contains(draw, ".generated_mesh = mesh_key");
    EXPECT_LT(draw.find("capture->write("), draw.find("draw_scene(*draw)"));
    EXPECT_EQ(Count(draw, "draw_scene(*draw)"), 1u);
    EXPECT_EQ(SourceHash(WithoutWhitespace(draw)), 0x64a031196ac79a17ull);
    const auto fragment = Read("res/shaders/plant_procgen.frag");
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(fragment)), 0x359792e6b6b2b51bull);
    Contains(fragment, "layout (location = 6) out uvec4 gDiagnosticIds;");
    Contains(Body(fragment, "float leafSurface("), "discard;");
    Before(Body(fragment, "void main()"), "leafSurface(uv)", "gDiagnosticIds = u_diagnosticIds;");
    Contains(fragment, "const int kLeafMaterial = 201;");
    Contains(fragment, "const int kBarkMaterial = 202;");
}

TEST(DiagnosticAttribution, ScentDecalAttributesOnlyContributingFragmentsSeparately) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/passes/GroundDecalPass.cpp"),
                           "void GroundDecalPass::execute(");
    Contains(draw, "!active() || !m_shader || !m_shader->IsValid()");
    const auto setup =
        Body(Read("src/luminumbra_client/rendering/rhi/gl/DecalDraw.cpp"), "DecalDraw::prepare(");
    Contains(setup, "diagnostic_attachment.emplace(Gl::Resources::name(registry, target),");
    Contains(setup, "Gl::Resources::name(registry, inputs.position)");
    Contains(setup, "ArrayRange{3}");
    Contains(draw, "draw_shader = capture->variant(draw_shader, false)");
    Contains(draw, ".shader_variant = \"scent_decal\"");
    Contains(draw, ".pass = DiagnosticPass::Forward");
    Contains(draw, ".generated_mesh = \"scent-decal/fullscreen-triangle\"");
    EXPECT_LT(draw.find("capture->write_current("), draw.find("draw_scene(*draw)"));
    EXPECT_EQ(Count(draw, "draw_scene(*draw)"), 1u);
    EXPECT_EQ(SourceHash(WithoutWhitespace(draw)), 0x60310e8c103e3c5cull);
    const auto shader = Read("res/shaders/scent_decal.frag");
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(shader, 6)), 0xf20076eac3d6845eull);
    EXPECT_EQ(Count(shader, "discard;"), 4u);
    Contains(shader, "layout (location = 6) out uvec4 gDiagnosticIds;");
    EXPECT_LT(shader.rfind("discard;"), shader.find("gDiagnosticIds = u_diagnosticIds;"));
    for (const auto* condition : {"!farWorldPosition(gPosition, gDepth, TexCoords, viewPos)",
                                  "dot(viewPos, viewPos) < 1e-8",
                                  "intensity <= 0.0025"}) {
        Contains(shader, std::string("if (") + condition + ") { discard; }");
    }
    Contains(shader,
             "#ifdef LUMIN_DIAG_IDS\n        discard;\n#else\n        FragColor = vec4(0.0);");
}

TEST(DiagnosticAttribution, ForwardWithoutStorageRetainsEachExactContributorAndRefusesCompletion) {
    const auto targets = TargetSources() + Read(kPass);
    const auto attach = Body(targets, "bool GBufferDiagnosticCapture::attach_forward(");
    const auto missing = Body(attach, "if (!state_->forward_targets)");
    Contains(missing, "abort();");
    Contains(missing, "return false;");
    EXPECT_EQ(missing.find("unsupported("), std::string::npos);
    const auto current = Body(targets, "void GBufferDiagnosticCapture::write_current(");
    const auto detached = Body(current, "if (!state_->framebuffer)");
    Contains(detached, "submission.pass == DiagnosticPass::Forward");
    Contains(detached, "record_contributor();");
    Contains(current, "abort();");
    Contains(current, "\":contributor_only\"");
    Contains(current, "submission.shader_variant.empty()");
    Contains(current, "submission.shader_variant.size() > 1024 - suffix.size()");
    EXPECT_LT(current.find("1024 - suffix.size()"), current.find("const std::string label"));
    Contains(current, "auto contributor = submission;");
    Contains(current, "contributor.shader_variant = label;");
    Contains(current, "state_->table.submit(contributor, id)");
    Contains(current, "diagnostic_contributor_label_limit");
    Contains(current, "diagnostic_contributor_identity_refused");
    EXPECT_EQ(Count(current, "record_contributor();"), 2u); // Detached and failed variant.
    using namespace Luminumbra::Rendering;
    DiagnosticDrawTable table;
    DiagnosticSubmission submission{.mesh_path = {},
                                    .shader_variant = "foliage_cpu:contributor_only",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::Forward,
                                    .provenance = DiagnosticProvenance::Unknown,
                                    .generated_mesh = "foliage/crossed-cards"};
    DiagnosticId first{}, second{}, invalid{};
    ASSERT_TRUE(table.submit(submission, first));
    ASSERT_TRUE(table.submit(submission, second));
    EXPECT_NE(first[0], second[0]);
    EXPECT_EQ(first[1], second[1]);
    EXPECT_EQ(first[2], 0u);
    EXPECT_EQ(first[3], 513u);
    const auto before = table.json();
    submission.lod = 256;
    EXPECT_FALSE(table.submit(submission, invalid));
    EXPECT_EQ(table.json(), before);
    submission.lod = 0;
    submission.generated_mesh = "../invalid";
    EXPECT_FALSE(table.submit(submission, invalid));
    EXPECT_EQ(table.json(), before);
}

TEST(DiagnosticAttribution, LaterAttachmentsPreserveIdsBuffersAndExtentAcrossStages) {
    const auto attach = Body(TargetSources(), "bool GBufferDiagnosticCapture::attach_target(");
    Contains(attach,
             "const bool already_captured = forward ? state_->forward_captured : state_->captured");
    Contains(attach, "targets.extent().width != extent.width");
    Contains(attach, "targets.extent().height != extent.height");
    Contains(attach, "diagnostic_continuation_extent_mismatch");
    EXPECT_LT(attach.find("diagnostic_continuation_extent_mismatch"),
              attach.find("targets.ensure("));
    Contains(attach, "if (forward || already_captured)");
    const auto clear = Body(attach, "if (!already_captured)");
    Contains(clear,
             "glClearTexImage(\n            state_->attachment_lease.texture(), 0, "
             "GL_RGBA_INTEGER, GL_UNSIGNED_INT, nullptr)");
    EXPECT_EQ(Count(attach, "glClearTexImage("), 1u);
    EXPECT_LT(attach.find("if (!complete)"), attach.find("if (!already_captured)"));
}

TEST(DiagnosticAttribution, WaterAttributesOriginalChunkSubmissionsOnTheContributorPlane) {
    const auto source = Read("src/luminumbra_client/rendering/passes/WaterPass.cpp");
    const auto draw = Body(source, "WaterPass::execute(");
    const auto shader = Read("res/shaders/water.frag");
    ForwardSubmissionContract(draw, shader, true, "graphics().draw_water(");
    const auto adapter = Read("src/luminumbra_client/rendering/rhi/gl/WaterDraw.cpp");
    const auto execute = Body(adapter, "WaterResult Gl::draw_water(");
    const auto submit = Body(adapter, "WaterDrawStats submit(");
    const auto attach = Body(Read("src/luminumbra_client/rendering/rhi/gl/DrawResources.cpp"),
                             "void attach_forward(");
    Contains(WithoutWhitespace(draw),
             "Rhi::attach_forward(diagnostic_attachment,*registry,scene.target,");
    Contains(attach, "glGetNamedFramebufferAttachmentParameteriv(");
    Contains(attach, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE");
    Contains(attach, "if (attachment_type == GL_TEXTURE)");
    Contains(attach, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME");
    Contains(draw, ".attribute = GBufferDiagnosticCapture::Current() ? +attribute : nullptr");
    Contains(execute,
             "result.stats = submit(draw.resources, draw.items, model_location, draw.attribute);");
    Contains(Body(adapter, "WaterVisibilityMask capture_visibility("),
             "submit(draw.resources, draw.items, model_location, nullptr);");
    Contains(submit, "for (const auto& item : items)");
    Before(submit, "glUniformMatrix4fv(model_location", "attribute(item);");
    Before(submit, "attribute(item);", "AttributedGl::Submit(");
    Contains(draw, "item.model != translated || item.model[3].w != 1.0f");
    Contains(draw, "water_shader_unavailable");
    Contains(draw, "if (!draw_shader || !draw_shader->IsValid())");
    const auto unavailable = Body(draw, "if (!draw_shader || !draw_shader->IsValid())");
    Contains(unavailable, "capture->unsupported(");
    Before(unavailable, "Rhi::water_shader_unavailable();", "return {};");
    Before(Body(adapter, "void water_shader_unavailable("), "begin_water();", "end_water();");
    const auto restore = Body(adapter, "void end_water(");
    Contains(restore, "glDepthMask(GL_TRUE);");
    Contains(restore, "glDisable(GL_BLEND);");
    Contains(restore, "glEnable(GL_CULL_FACE);");
    Contains(draw, "water_submission_transform_unavailable");
    Contains(draw, "for (int axis = 0; axis < 3 && refusal.empty(); ++axis)");
    Contains(draw, "!std::isfinite(coordinate) || std::trunc(coordinate) != coordinate");
    Contains(draw, "coordinate <= -16777216.0 || coordinate >= 16777216.0");
    Contains(draw, "coordinate < std::numeric_limits<std::int32_t>::min()");
    Contains(draw, "coordinate > std::numeric_limits<std::int32_t>::max()");
    Contains(draw, "water_submission_chunk_unavailable");
    EXPECT_LT(draw.find("water_submission_chunk_unavailable"),
              draw.find("static_cast<std::int32_t>(coordinate)"));
    // Refusals are recorded and the original draw continues; nothing throws past the restore.
    EXPECT_EQ(Count(draw, "throw "), 0u);
    Contains(draw, "capture->clear_current_identity();");
    Contains(draw, "\"water/chunk/\" + std::to_string(chunk[0])");
    Contains(draw, "std::to_string(chunk[1])");
    Contains(draw, "std::to_string(chunk[2])");
    Contains(draw, "std::to_string(item.element_count)");
    Contains(draw, ".chunk = chunk");
    Contains(draw, ".shader_variant = \"water\"");
    Contains(draw, ".generated_mesh = mesh_key");
    EXPECT_EQ(Count(adapter, "glDrawElements,"), 1u);
    EXPECT_LT(shader.rfind("discard;"), shader.find("gDiagnosticIds ="));
    EXPECT_EQ(SourceHash(WithoutWhitespace(draw)), 0x7fa282aacf033426ull);
    EXPECT_EQ(SourceHash(WithoutWhitespace(execute + submit)), 0xfa9b9ef4bda2a06full);
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(shader, 3)), 0x38f7d033df1dba16ull);
    EXPECT_EQ(SourceHash(WithoutWhitespace(Body(adapter, "void generate_caustics("))),
              0xca6881c3f24240baull);
}

TEST(DiagnosticAttribution, GlassAttributesEachPaneBeforeOitResolveWithoutReplacingItsIds) {
    const auto source = Read("src/luminumbra_client/rendering/passes/GlassOitPass.cpp");
    const auto adapter = Read("src/luminumbra_client/rendering/rhi/gl/GlassDraw.cpp");
    const auto entry = Body(source, "void GlassOitPass::execute_accum(");
    const auto draw = Body(adapter, "bool Gl::draw_glass(");
    const auto shader = Read("res/shaders/glass_oit.frag");
    Contains(entry, ".diagnostic_source = capture ? m_accum_shader.get() : nullptr");
    Contains(WithoutWhitespace(Body(entry, "if (capture && !inputs.shared.quad)")),
             "capture->unsupported(\"glass_resolve_unavailable\",0,DiagnosticOwnership::Live,"
             "DiagnosticPass::Forward);");
    Contains(draw, "std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;");
    Contains(WithoutWhitespace(draw),
             "diagnostic_attachment.emplace(storage->m_fbo,storage->m_accum_tex,"
             "DiagnosticExtent{draw.extent.width,draw.extent.height});");
    Before(draw, "glClearBufferfv(GL_COLOR, 1", "diagnostic_attachment.emplace(");
    Before(
        draw, "diagnostic_attachment.emplace(", "capture->variant(draw.diagnostic_source, false)");
    Before(draw, "capture->variant(", "bind_program(program);");
    Before(draw, "GlassPaneBindings diagnostic_pane_locations;", "pane_locations(");
    Contains(
        WithoutWhitespace(draw),
        "pane_locations(program==draw.program?draw.bindings:diagnostic_pane_locations,program)");
    Before(draw, "pane_locations(", "for (const GlassPaneItem& pane : draw.panes)");
    const auto panes = Body(draw, "for (const GlassPaneItem& pane : draw.panes)");
    EXPECT_EQ(panes.find("setMat4(\"u_model\""), std::string::npos);
    Contains(panes, "glUniformMatrix4fv(pane_loc[kPaneModel], 1, GL_FALSE, &pane.model[0][0]);");
    Contains(panes, "glUniform3fv(pane_loc[kPaneTint], 1, &pane.tint[0]);");
    Contains(panes, "glUniform1f(pane_loc[kPaneThickness], pane.thickness);");
    Before(panes, "capture->write_current({.mesh_path = {},", "AttributedGl::Submit");
    EXPECT_EQ(Count(draw, "capture->write_current("), 1u);
    Contains(panes, ".lod = 0");
    Contains(panes, ".ownership = DiagnosticOwnership::Live");
    Contains(panes, ".pass = DiagnosticPass::Forward");
    Contains(panes, ".provenance = DiagnosticProvenance::Mesh");
    Contains(draw, ".shader_variant = \"glass_oit\"");
    Contains(draw, ".generated_mesh = \"glass/unit-pane\"");
    EXPECT_EQ(Count(draw, "Submit(glDrawArrays,"), 1u);
    Contains(shader, "uniform float u_opacity = 0.85;");
    Contains(panes, "glUniform1f(pane_loc[kPaneOpacity], pane.opacity);");
    Before(shader, "if (alpha <= 0.0) discard;", "outDivergence = glassDivergence(uv);");
    Before(shader, "outDivergence = glassDivergence(uv);", "gDiagnosticIds =");
    EXPECT_LT(shader.find("outReveal ="), shader.find("gDiagnosticIds ="));
    Contains(shader,
             "#ifdef LUMIN_DIAG_IDS\nlayout (location = 6) out uvec4 gDiagnosticIds;\n"
             "uniform uvec4 u_diagnosticIds;\n#endif");
    Contains(shader, "    gDiagnosticIds = u_diagnosticIds;\n#endif");
    EXPECT_EQ(Count(shader, "gDiagnosticIds ="), 1u);
    Contains(entry, "PaneCoverageRefusal pane_coverage;");
    Before(entry, "graphics().draw_glass(", "pane_coverage.disarm();");
    Contains(Body(source, "class PaneCoverageRefusal"), "\"glass_accumulation_unavailable\"");
    Before(draw, "valid_runtime_glass", "glClearBufferfv(GL_COLOR, 0");
    Before(draw, "diagnostic_attachment.emplace(", "draw_runtime_glass(");
    const auto runtime = Body(adapter, "void draw_runtime_glass(");
    const auto instances = Body(runtime, "for (const auto& model : batch.models)");
    Before(instances, "capture->write_current(", "AttributedGl::Submit(glDrawElements,");
    Contains(instances, ".mesh_path = batch.mesh_path");
    Contains(instances, ".generated_mesh = batch.generated_mesh");
    Contains(instances, ".lod = batch.lod");
    Contains(instances, ".pass = DiagnosticPass::Forward");
    EXPECT_EQ(SourceHash(WithoutWhitespace(entry + draw + runtime)), 0xf4c609b033898363ull);
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(shader)), 0x1c3a913ac348334full);
    const auto resolve = Body(source, "void GlassOitPass::execute_resolve(") +
                         Body(adapter, "bool Gl::resolve_glass(");
    EXPECT_EQ(resolve.find("Diagnostic"), std::string::npos);
    EXPECT_EQ(SourceHash(WithoutWhitespace(resolve)), 0x0c5c7f7758de38edull);
}

namespace {
// Synthetic sites carry their generated crest depth in crest.y; the selector
// receives it through the same callback the survey uses for world queries.
Luminumbra::Rendering::WaterfallSite SurveySite(float drop_height, float crest_depth) {
    Luminumbra::Rendering::WaterfallSite site;
    site.drop_height = drop_height;
    site.crest.y = crest_depth;
    return site;
}

constexpr auto kSurveyCrestDepth = [](const Luminumbra::Rendering::WaterfallSite& site) {
    return site.crest.y;
};
} // namespace

TEST(WaterfallSurvey, SelectionHandlesEmptySingleTiesAndBothRanksInBakedOrder) {
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    const auto empty = SelectSurveyWaterfalls({}, kSurveyCrestDepth);
    EXPECT_EQ(empty.count, 0u);
    EXPECT_EQ(empty.indices, (std::array<std::size_t, 2>{0, 0}));
    std::array<Luminumbra::Rendering::WaterfallSite, 5> sites{};
    for (auto& site : sites) {
        site.crest.y = 1.0f; // All deep: ranking falls back to drop height alone.
    }
    sites[0].drop_height = 4;
    sites[1].drop_height = 3;
    sites[2].drop_height = 12;
    sites[3].drop_height = 12;
    sites[4].drop_height = 2;
    const auto single = SelectSurveyWaterfalls(std::span(sites).first(1), kSurveyCrestDepth);
    EXPECT_EQ(single.count, 1u);
    EXPECT_EQ(single.indices, (std::array<std::size_t, 2>{0, 1}));
    const auto selected = SelectSurveyWaterfalls(sites, kSurveyCrestDepth);
    EXPECT_EQ(selected.count, 2u);
    EXPECT_EQ(selected.indices, (std::array<std::size_t, 2>{2, 3}));
    EXPECT_EQ(SelectSurveyWaterfalls(sites, kSurveyCrestDepth).indices, selected.indices);
    sites[4].drop_height = 10;
    sites[3].drop_height = 1;
    EXPECT_EQ(SelectSurveyWaterfalls(sites, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{2, 4}));
}

TEST(WaterfallSurvey, DeepCrestsOutrankShallowSitesWithTallerDrops) {
    using Luminumbra::Rendering::kWaterfallFullCrestDepth;
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    EXPECT_FLOAT_EQ(kWaterfallFullCrestDepth, 0.25f);
    // A 5 cm trickle with a tall drop loses to a real waterfall with a short drop.
    const std::array sites{SurveySite(30.0f, 0.05f), SurveySite(6.0f, 0.4f)};
    const auto selected = SelectSurveyWaterfalls(sites, kSurveyCrestDepth);
    EXPECT_EQ(selected.count, 2u);
    EXPECT_EQ(selected.indices, (std::array<std::size_t, 2>{1, 0}));
    // The threshold is inclusive: exactly the full depth counts as deep.
    const std::array edge{SurveySite(30.0f, 0.2499f), SurveySite(6.0f, kWaterfallFullCrestDepth)};
    EXPECT_EQ(SelectSurveyWaterfalls(edge, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{1, 0}));
}

TEST(WaterfallSurvey, ShallowSitesFillSurveyWhenNoDeepCrestExists) {
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    const std::array sites{SurveySite(5.0f, 0.06f),
                           SurveySite(14.0f, 0.05f),
                           SurveySite(9.0f, 0.2f),
                           SurveySite(14.0f, 0.1f)};
    const auto selected = SelectSurveyWaterfalls(sites, kSurveyCrestDepth);
    EXPECT_EQ(selected.count, 2u);
    EXPECT_EQ(selected.indices, (std::array<std::size_t, 2>{1, 3})); // Drop order, baked ties.
}

TEST(WaterfallSurvey, OneDeepSiteLeadsAndTheTallestShallowSiteFillsTheSecondSlot) {
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    const std::array sites{SurveySite(20.0f, 0.05f),
                           SurveySite(25.0f, 0.1f),
                           SurveySite(3.0f, 0.5f),
                           SurveySite(18.0f, 0.2f)};
    const auto selected = SelectSurveyWaterfalls(sites, kSurveyCrestDepth);
    EXPECT_EQ(selected.count, 2u);
    EXPECT_EQ(selected.indices, (std::array<std::size_t, 2>{2, 1}));
    // Deep sites arriving late still displace shallow ones in both ranks.
    const std::array late{SurveySite(40.0f, 0.05f),
                          SurveySite(35.0f, 0.1f),
                          SurveySite(4.0f, 0.3f),
                          SurveySite(2.0f, 0.3f)};
    EXPECT_EQ(SelectSurveyWaterfalls(late, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{2, 3}));
}

TEST(WaterfallSurvey, EqualDropTiesKeepBakedOrderWithinEachDepthClass) {
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    const std::array deep{SurveySite(8.0f, 0.3f),
                          SurveySite(8.0f, 0.5f),
                          SurveySite(8.0f, 0.4f),
                          SurveySite(8.0f, 0.9f)};
    EXPECT_EQ(SelectSurveyWaterfalls(deep, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{0, 1}));
    const std::array shallow{
        SurveySite(8.0f, 0.05f), SurveySite(8.0f, 0.1f), SurveySite(8.0f, 0.15f)};
    EXPECT_EQ(SelectSurveyWaterfalls(shallow, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{0, 1}));
    // A deep tie leads a shallow tie of the same drop regardless of baked order.
    const std::array mixed{SurveySite(8.0f, 0.05f), SurveySite(8.0f, 0.3f)};
    EXPECT_EQ(SelectSurveyWaterfalls(mixed, kSurveyCrestDepth).indices,
              (std::array<std::size_t, 2>{1, 0}));
}

TEST(WaterfallSurvey, DepthCallbackRunsOncePerSite) {
    using Luminumbra::Rendering::SelectSurveyWaterfalls;
    const std::array sites{SurveySite(1.0f, 0.1f),
                           SurveySite(2.0f, 0.3f),
                           SurveySite(3.0f, 0.05f),
                           SurveySite(4.0f, 0.4f)};
    std::size_t calls = 0;
    const auto selected = SelectSurveyWaterfalls(sites, [&](const auto& site) {
        ++calls;
        return site.crest.y;
    });
    EXPECT_EQ(calls, sites.size());
    EXPECT_EQ(selected.indices, (std::array<std::size_t, 2>{3, 1}));
    calls = 0;
    const auto none = SelectSurveyWaterfalls({}, [&](const auto&) {
        ++calls;
        return 1.0f;
    });
    EXPECT_EQ(none.count, 0u);
    EXPECT_EQ(calls, 0u);
}

TEST(WaterfallSurvey, FramesDownstreamAndHandlesDegenerateRuns) {
    using Luminumbra::Rendering::SurveyWaterfallDownstream;
    Luminumbra::Rendering::WaterfallSite site;
    site.crest = glm::vec3(10, 25, 20);
    site.foot = glm::vec3(10, 5, 28);
    EXPECT_EQ(SurveyWaterfallDownstream(site), glm::vec3(0, 0, 1));
    site.foot = glm::vec3(7, 5, 16);
    EXPECT_NEAR(
        glm::length(SurveyWaterfallDownstream(site) - glm::vec3(-0.6f, 0, -0.8f)), 0.0f, 0.00001f);
    for (float invalid : {0.0f,
                          0.0001f,
                          std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity()}) {
        site.foot = site.crest + glm::vec3(0, -20, invalid);
        EXPECT_EQ(SurveyWaterfallDownstream(site), glm::vec3(1, 0, 0));
    }
}

TEST(WaterfallSurvey, BakedEndpointsAreaFacingAndDiagnosticIndicesStayTogether) {
    using Luminumbra::Rendering::WaterfallPass;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto preset = nlohmann::json::parse(R"({
        "schema_rev": 6,
        "generation_params": {
            "terrain": {
                "base_frequency": 0.04, "base_amplitude": 70.0, "octaves": 1,
                "persistence": 0.5, "lacunarity": 2.0, "height_offset": 20.0
            },
            "features": {
                "caves_enabled": false, "cave_frequency": 0.02,
                "rivers_enabled": true, "river_pv_min": -0.5, "river_pv_max": -0.49,
                "river_max_carve": 1.0
            }
        }
    })");
    const auto loaded = Luminumbra::world::LoadTerrainPresetFromJson(preset, root / "data");
    ASSERT_TRUE(loaded.ok);
    const Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, loaded.params, 424242);
    WaterfallPass pass;
    EXPECT_TRUE(pass.waterfall_sites().empty());
    auto geometry = pass.build_geometry(world);
    ASSERT_FALSE(geometry.sites.empty());
    ASSERT_EQ(geometry.vertices.size(), geometry.sites.size() * 72u);
    const auto& cached = pass.waterfall_sites(world);
    ASSERT_EQ(geometry.sites.size(), cached.size());
    // The default detection lattice bounds this scan; each site has exactly 12 vertices.
    for (std::size_t index = 0; index < geometry.sites.size(); ++index) {
        const auto& site = geometry.sites[index];
        EXPECT_EQ(site.crest, cached[index].crest);
        EXPECT_EQ(site.foot, cached[index].foot);
        EXPECT_GE(world.WaterLevelAt(site.crest.x, site.crest.z) -
                      world.GetTerrainHeightAt(site.crest.x, site.crest.z),
                  Luminumbra::Rendering::WaterfallDetectParams{}.min_crest_water_depth);
        const auto vertex = [&](std::size_t offset) {
            const auto base = index * 72u + offset * 6u;
            return glm::vec3(
                geometry.vertices[base], geometry.vertices[base + 1], geometry.vertices[base + 2]);
        };
        const auto top = (vertex(0) + vertex(5)) * 0.5f;
        const auto bottom = (vertex(1) + vertex(2)) * 0.5f;
        EXPECT_NEAR(top.x, site.crest.x, 0.001f);
        EXPECT_NEAR(top.z, site.crest.z, 0.001f);
        EXPECT_FLOAT_EQ(top.y, world.GetTerrainHeightAt(site.crest.x, site.crest.z));
        EXPECT_NEAR(bottom.x, site.foot.x, 0.001f);
        EXPECT_NEAR(bottom.z, site.foot.z, 0.001f);
        // Neither end can float at the generated level before a live grid arrives.
        EXPECT_NEAR(bottom.y, world.GetTerrainHeightAt(site.foot.x, site.foot.z), 0.001f);
        EXPECT_NEAR(vertex(6).y, bottom.y + 0.10f, 0.001f);
        const auto triangle_normal = glm::cross(vertex(1) - vertex(0), vertex(2) - vertex(0));
        EXPECT_GT(glm::length(triangle_normal), 0.0f);
        EXPECT_GT(glm::dot(triangle_normal, glm::vec3(site.flow_dir.x, 0, site.flow_dir.y)), 0.0f);
        EXPECT_GT(top.y, bottom.y);
    }
    const auto expected_crest = geometry.sites.front().crest;
    const auto expected_top = geometry.vertices[1];
    const auto site_count = geometry.sites.size();
    pass.begin_adoption(std::move(geometry)); // No GL upload; inspection works during adoption.
    ASSERT_EQ(pass.waterfall_sites().size(), site_count);
    EXPECT_EQ(pass.waterfall_sites().front().crest, expected_crest);
    EXPECT_FLOAT_EQ(pass.sheet_diagnostic(0).top_y, expected_top);
    const auto selected = Luminumbra::Rendering::SelectSurveyWaterfalls(
        pass.waterfall_sites(), [](const Luminumbra::Rendering::WaterfallSite&) { return 1.0f; });
    EXPECT_GT(selected.count, 0u);
    pass.waterfall_cache().clear();
    EXPECT_EQ(pass.waterfall_sites().size(), site_count); // Cache retirement retains baked sites.
    auto invalid = WaterfallPass::PreparedGeometry{};
    invalid.sites.resize(1);
    EXPECT_THROW(pass.begin_adoption(std::move(invalid)), std::length_error);
    EXPECT_EQ(pass.waterfall_sites().size(), site_count);
    pass.update_liveness(world, nullptr);
    pass.execute({}); // Incomplete geometry/missing shader must submit nothing.
    for (std::size_t index :
         {std::size_t{0}, site_count, std::numeric_limits<std::size_t>::max()}) {
        EXPECT_EQ(pass.sheet_diagnostic(index).sheet_draws, 0u);
        EXPECT_EQ(pass.sheet_diagnostic(index).frame_sheet_draws, 0u);
        EXPECT_FLOAT_EQ(pass.sheet_diagnostic(index).live_factor, 0.0f);
    }
    pass.begin_adoption({});
    EXPECT_TRUE(pass.waterfall_sites().empty());
    EXPECT_EQ(pass.sheet_diagnostic(0).sheet_draws, 0u);
    pass.destroy_geometry();
    EXPECT_EQ(pass.sheet_diagnostic(0).frame_sheet_draws, 0u);
}

TEST(WaterfallSurvey, TopUpdateAndDefectDiagnosticsStayOutsideDrawSubmission) {
    const auto source = Read("src/luminumbra_client/rendering/passes/WaterfallPass.cpp");
    Contains(Body(source, "void WaterfallPass::update_liveness("), "update_sheet_heights(world);");
    Contains(Body(source, "void WaterfallPass::destroy_geometry()"), "m_sheet_grids.clear();");
    const auto update = Body(source, "void WaterfallPass::update_sheet_heights(");
    Contains(update, "std::min(std::size_t{16}, m_sheet_sites.size())");
    Contains(update, "std::abs(height - previous) > 0.05f");
    Contains(update, "*grid != cell.has_value()");
    Contains(update, "std::array<std::size_t, 3>{0, 3, 5}");
    Contains(update, "std::array<std::size_t, 3>{1, 2, 4}");
    Contains(update, "foot_y + kPoolLift");
    Contains(update, "m_geometry.update(index,");
    const auto adapter = Read("src/luminumbra_client/rendering/rhi/gl/WaterfallDraw.cpp");
    const auto upload = Body(adapter, "void WaterfallGeometry::update(");
    Contains(upload, "glBufferSubData(");
    Contains(upload, "(site % kSitesPerPage) * vertices.size_bytes()");
    Contains(upload, "storage->pages[site / kSitesPerPage]->vbo");
    EXPECT_EQ(Body(source, "void WaterfallPass::execute(").find("update_sheet_heights"),
              std::string::npos);
    const auto host = Body(source, "void WaterfallPass::execute(");
    Contains(host, "const auto uniforms = sheet_uniforms(i);");
    Contains(host, "m_visible.push_back({i, uniforms});");
    const auto draw = Body(adapter, "bool Gl::draw_waterfalls(");
    Contains(draw, "glUniform1f(sheet_loc[kSheetCrestY], uniforms.crest_y);");
    EXPECT_EQ(draw.find("glUniform1f(sheet_loc[kSheetCrestY], s.crest.y);"), std::string::npos);
    const auto survey = Read("src/luminumbra_client/rendering/SceneSurvey.cpp");
    Contains(survey, "ClassifyWaterfallSheet(diagnostic.top_y,");
    for (const auto field : {"\"top_y\"", "\"bed_y\"", "\"crest_grid\"", "\"flags\""}) {
        Contains(survey, field);
    }
}

TEST(DiagnosticAttribution, WaterfallAttributesOnlySubmittedSheetPoolSlotsAndNonzeroAlpha) {
    const auto host = Body(Read("src/luminumbra_client/rendering/passes/WaterfallPass.cpp"),
                           "void WaterfallPass::execute(");
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/WaterfallDraw.cpp"),
                           "bool Gl::draw_waterfalls(");
    const auto shader = Read("res/shaders/waterfall.frag");
    ForwardSubmissionContract(draw, shader);
    Before(draw, "color_attachment(target, 0, extent, color)", "diagnostic_attachment.emplace(");
    Contains(WithoutWhitespace(draw), "diagnostic_attachment.emplace(target,color,");
    Contains(host, "m_geometry_built && m_geometry.handle() && !m_sheet_sites.empty()");
    Before(host, "if (live < 0.02f)", "m_visible.push_back({i, uniforms});");
    Contains(Body(host, "if (live < 0.02f)"), "continue;");
    Contains(host, ".sheets = m_visible");
    Before(draw, "if (!draw.sheets.empty())", "diagnostic_attachment.emplace(");
    Contains(draw, "glBindVertexArray(page->vao)");
    Contains(draw, "prefix = \"waterfall/sheet-pool/\"");
    Contains(draw, "std::to_chars(digits, key.data() + key.size() - suffix.size(), i)");
    Contains(draw, ".shader_variant = \"waterfall\"");
    Contains(draw, ".generated_mesh = mesh_key");
    Contains(WithoutWhitespace(draw), "static_cast<GLint>((i%kSitesPerPage)*12),12");
    Contains(WithoutWhitespace(draw), "static_cast<GLint>((i%kSitesPerPage)*12)+part*6,6");
    EXPECT_EQ(Count(draw, "glDrawArrays,"), 1u);
    EXPECT_EQ(Count(draw, "submit_arrays,"), 1u);
    Contains(shader, "#ifdef LUMIN_DIAG_IDS\n    if (alpha <= 0.0) { discard; }");
    EXPECT_LT(shader.find("alpha *= clamp(u_live_factor"), shader.find("discard;"));
    EXPECT_LT(shader.find("discard;"), shader.find("gDiagnosticIds ="));
    Contains(host, "waterfall_shader_unavailable");
    EXPECT_EQ(SourceHash(WithoutWhitespace(host + draw)), 0x915e6c9d25e5568dull);
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(shader, 3)), 0x29c4d82af4cc8b4dull);
}

TEST(DiagnosticAttribution, ParticleBatchAttributesAllEmitterKindsAtTheOriginalDraw) {
    const auto host = Body(Read("src/luminumbra_client/rendering/passes/ParticlePass.cpp"),
                           "ParticlePass::execute(");
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/ParticleDraw.cpp"),
                           "bool Gl::draw_particles(");
    const auto shader = Read("res/shaders/magical_particles.frag");
    ForwardSubmissionContract(draw, shader);
    Contains(WithoutWhitespace(host), "m_frame_instance_count==0||!m_buffers.handle()");
    Before(host, "if (!ctx.fullscreen.scene.target)", "graphics().draw_particles(draw)");
    Before(draw, "color_attachment(target, 0, extent, color)", "diagnostic_attachment.emplace(");
    Contains(draw, "diagnostic_attachment.emplace(target, color,");
    const auto attachment = Body(Read("src/luminumbra_client/rendering/rhi/gl/ReadPixels.cpp"),
                                 "bool Gl::color_attachment(");
    Contains(attachment, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE");
    Contains(attachment, "kind == GL_TEXTURE ? name : 0");
    Contains(attachment, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME");
    Contains(draw, ".shader_variant = \"magical_particles\"");
    Contains(draw, ".generated_mesh = \"particles/instanced-billboards\"");
    Contains(draw, "glBindVertexBuffer(0, storage->buffers[draw.ring], 0, sizeof(InstanceRecord))");
    Contains(WithoutWhitespace(draw),
             "AttributedGl::Submit(glDrawArraysInstanced,"
             "geometry_points?GLenum{GL_POINTS}:GLenum{GL_TRIANGLE_STRIP},0,"
             "geometry_points?1:4,static_cast<GLsizei>(draw.count))");
    EXPECT_EQ(Count(draw, "glDrawArraysInstanced,"), 1u);
    Contains(shader, "if (shape <= 0.0)");
    Contains(shader, "if (finalColor.a < 0.01)");
    EXPECT_EQ(Count(shader, "discard;"), 2u);
    EXPECT_LT(shader.rfind("discard;"), shader.find("gDiagnosticIds ="));
    EXPECT_LT(shader.find("FragColor = finalColor;"), shader.find("gDiagnosticIds ="));
    EXPECT_EQ(SourceHash(WithoutWhitespace(host + draw)), 0xbc4de8d52b027002ull);
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(shader, 2)), 0x9922d065e6512411ull);
}

TEST(DiagnosticAttribution, WeatherOverlayAttributesItsOriginalOpaqueCompositeDraw) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/passes/SkyboxPass.cpp"),
                           "const glm::mat4& projection)");
    const auto shader = Read("res/shaders/weather_system.frag");
    ForwardSubmissionContract(draw, shader, true);
    const auto attach = Body(Read("src/luminumbra_client/rendering/rhi/gl/DrawResources.cpp"),
                             "void attach_forward(");
    Contains(attach, "glGetNamedFramebufferAttachmentParameteriv(framebuffer,");
    Contains(Body(attach, "if (!framebuffer || !glIsFramebuffer(framebuffer))"),
             "diagnostic_attachment.emplace(0u, 0u,");
    Contains(attach, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE");
    Contains(attach, "if (attachment_type == GL_TEXTURE)");
    Contains(attach, "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME");
    Contains(WithoutWhitespace(attach),
             "diagnostic_attachment.emplace(framebuffer,static_cast<GLuint>(color_texture),");
    Contains(draw, ".shader_variant = \"weather_overlay\"");
    Contains(draw, ".generated_mesh = \"weather-overlay/fullscreen-quad\"");
    EXPECT_LT(draw.find("if (!m_weather_shader"), draw.find("Rhi::attach_forward("));
    EXPECT_LT(draw.find("if (!registry.valid(scene.target)"), draw.find("Rhi::attach_forward("));
    EXPECT_EQ(Count(draw, "graphics().draw_fullscreen("), 1u);
    const auto submit =
        Body(Read("src/luminumbra_client/rendering/rhi/gl/GraphicsDevice.cpp"), "void submit(");
    EXPECT_EQ(Count(submit, "glDrawArrays,"), 1u);
    EXPECT_LT(submit.find("draw.write(program)"), submit.find("glDrawArrays,"));
    EXPECT_EQ(draw.find("weather_overlay_contributor_uninstrumented"), std::string::npos);
    using namespace Luminumbra::Rendering;
    DiagnosticDrawTable table;
    DiagnosticId id{};
    ASSERT_TRUE(table.submit({.mesh_path = {},
                              .shader_variant = "weather_overlay",
                              .chunk = {},
                              .lod = 0,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::Forward,
                              .provenance = DiagnosticProvenance::Mesh,
                              .generated_mesh = "weather-overlay/fullscreen-quad"},
                             id));
    EXPECT_NE(id[0], 0u);
    EXPECT_NE(id[1], 0u);
    EXPECT_EQ(id[2], 0u);
    EXPECT_EQ(id[3], 513u);
    EXPECT_TRUE(table.complete_coverage());
}

TEST(DiagnosticAttribution, WeatherOverlayZeroAlphaDiscardsBeforeWritingContributorIds) {
    const auto shader = Read("res/shaders/weather_system.frag");
    // The live composite is opaque and currently has no production discards.
    // Guard the actual output alpha rather than approximating its weather effects.
    Contains(shader, "FragColor = vec4(finalColor, 1.0);");
    Contains(shader, "if (FragColor.a <= 0.0) { discard; }");
    EXPECT_EQ(Count(shader, "discard;"), 1u);
    EXPECT_EQ(Count(WithoutDiagnosticBlocks(shader, 3), "discard;"), 0u);
    EXPECT_LT(shader.find("FragColor = vec4(finalColor, 1.0);"), shader.find("discard;"));
    EXPECT_LT(shader.find("discard;"), shader.find("gDiagnosticIds = u_diagnosticIds;"));
}

TEST(DiagnosticAttribution, WeatherOverlayCaptureOffBytesAndCaptureProgramRestorationArePinned) {
    const auto source = Read("src/luminumbra_client/rendering/passes/SkyboxPass.cpp");
    const auto draw = Body(source, "const glm::mat4& projection)");
    EXPECT_EQ(SourceHash(WithoutForwardSubmissionDiagnostics(draw, "m_weather_shader")),
              0x72d557a9a38d747dull);
    EXPECT_EQ(SourceHash(WithoutDiagnosticBlocks(Read("res/shaders/weather_system.frag"), 3)),
              0x387d1011e7d575c7ull);
    Contains(draw, "WeatherProgramRestore diagnostic_program;");
    Contains(draw, "diagnostic_program.shader = m_weather_shader.get();");
    const auto restore = Body(source, "~WeatherProgramRestore()");
    Contains(restore, "if (shader) {\n            shader->use();");
    // Attachment destruction precedes restoring the production program, also on unwind.
    EXPECT_LT(draw.find("WeatherProgramRestore diagnostic_program;"),
              draw.find("std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;"));
}

TEST_F(DiagnosticAttributionGl, ContinuationsRetainEachPlaneAndRefuseExtentChangesBeforeLeasing) {
    for (const bool forward_pass : {false, true}) {
        table_.clear();
        DiagnosticTargets forward;
        GBufferDiagnosticCapture capture(targets_, table_, &forward);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        if (forward_pass) {
            capture.detach();
            ASSERT_TRUE(capture.attach_forward(
                RenderProbe::Framebuffer(pass_.gbuffer()),
                RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                {32, 32}));
        }
        auto& selected = forward_pass ? forward : targets_;
        const auto texture = selected.texture();
        const DiagnosticId sentinel{9, 8, 7, 6};
        glClearTexImage(texture, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, sentinel.data());
        capture.detach();
        SetEntryState(false);
        if (forward_pass) {
            ASSERT_TRUE(capture.attach_forward(
                RenderProbe::Framebuffer(pass_.gbuffer()),
                RenderProbe::Name(pass_.gbuffer(), pass_.gbuffer().position()),
                {32, 32}));
        } else {
            ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        }
        EXPECT_EQ(selected.texture(), texture);
        EXPECT_FALSE(selected.reset());
        // The hidden fixture is fixed at 32x32: readback is bounded to 16 KiB.
        std::array<DiagnosticId, 32 * 32> pixels{};
        glGetTextureImage(texture,
                          0,
                          GL_RGBA_INTEGER,
                          GL_UNSIGNED_INT,
                          static_cast<GLsizei>(sizeof(pixels)),
                          pixels.data());
        for (const auto& pixel : pixels) {
            EXPECT_EQ(pixel, sentinel);
        }
        capture.detach();
        ExpectEntryState(false);

        GLuint smaller_texture = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &smaller_texture);
        glTextureStorage2D(smaller_texture, 1, GL_RGBA16F, 16, 32);
        auto smaller = pass_.gbuffer();
        smaller.images[0] =
            RenderProbe::Resources::import_texture(*smaller.owner, "smaller", smaller_texture);
        if (forward_pass) {
            EXPECT_FALSE(capture.attach_forward(
                RenderProbe::Framebuffer(smaller), smaller_texture, {16, 32}));
        } else {
            EXPECT_FALSE(capture.attach(smaller, {16, 32}));
        }
        EXPECT_EQ(selected.texture(), texture);
        EXPECT_EQ(selected.extent().width, 32u);
        EXPECT_EQ(selected.extent().height, 32u);
        EXPECT_FALSE(capture.complete());
        EXPECT_TRUE(selected.reset()); // Refusal did not acquire a lease.
        ExpectEntryState(false);
        const auto document = nlohmann::json::parse(table_.json());
        EXPECT_EQ(document.at("draws").back().at("shader_variant"),
                  "diagnostic_continuation_extent_mismatch");
        EXPECT_EQ(document.at("draws").back().at("pass"),
                  forward_pass ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
        glDeleteTextures(1, &smaller_texture);
    }
}

TEST(DiagnosticAttribution, DetachedForwardFallbackChecksLabelAndIdentityBoundsWithoutThrowing) {
    using namespace Luminumbra::Rendering;
    for (unsigned failure = 0; failure < 5; ++failure) {
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(table);
        const std::string label(failure == 0   ? 1007
                                : failure == 1 ? 1008
                                : failure == 2 ? 0
                                               : 5,
                                'x');
        DiagnosticSubmission submission{.mesh_path = {},
                                        .shader_variant = label,
                                        .chunk = {},
                                        .lod = failure == 3 ? 256u : 0u,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = DiagnosticProvenance::Mesh,
                                        .generated_mesh =
                                            failure == 4 ? "../escape" : "decal/mesh"};
        EXPECT_NO_THROW(capture.write_current(submission));
        EXPECT_FALSE(capture.complete());
        EXPECT_TRUE(capture.attachment_failed());
        const auto document = nlohmann::json::parse(table.json());
        if (failure == 3) {
            // An unencodable LOD cannot be copied into an unsupported table entry.
            EXPECT_TRUE(document.at("draws").empty());
        } else if (failure == 0) {
            EXPECT_EQ(document.at("draws").back().at("shader_variant"),
                      label + ":contributor_only");
        } else {
            EXPECT_EQ(document.at("draws").back().at("shader_variant"),
                      failure < 3 ? "diagnostic_contributor_label_limit"
                                  : "diagnostic_contributor_identity_refused");
        }
        if (failure != 3) {
            EXPECT_EQ(document.at("draws").back().at("pass"), DiagnosticPass::Forward);
        }
        if (failure >= 3) {
            EXPECT_TRUE(capture.refused());
            const auto refused = table.json();
            EXPECT_NO_THROW(capture.write_current(submission));
            EXPECT_EQ(table.json(), refused);
        }
    }
}

TEST(DiagnosticAttribution, OwnedPooledDrawPreservesCaptureWithoutQueries) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                           "bool FarVolumeGlDriver::DrawOwnedPooledTile(");
    Contains(draw, "~DiagnosticDrawResult()");
    Contains(draw, "!submitted && capture && capture->deferred_attached()");
    Contains(draw, "capture->abort()");
    Contains(draw, "diagnostic.submitted = success");
    Contains(draw, "return diagnostic.submitted");
    EXPECT_LT(draw.find("diagnostic{GBufferDiagnosticCapture::Current()}"),
              draw.find("if (!ownership_bound_"));
    auto packed = draw;
    std::erase_if(packed, [](unsigned char character) { return std::isspace(character) != 0; });
    Before(
        packed, "glBindVertexArray(pool_->vao)", "glBindBufferRange(GL_SHADER_STORAGE_BUFFER,5,");
    Before(packed,
           "glBindBufferRange(GL_SHADER_STORAGE_BUFFER,5,",
           "glBindBufferRange(GL_SHADER_STORAGE_BUFFER,6,");
    Before(
        packed, "glBindBufferRange(GL_SHADER_STORAGE_BUFFER,6,", "FarWorldDiagnosticDraw::Write(");
    EXPECT_LT(draw.find("FarWorldDiagnosticDraw::Write(index_count)"),
              draw.find("glDrawElementsBaseVertex,"));
    EXPECT_LT(draw.find("glDrawElementsBaseVertex,"), draw.find("diagnostic.submitted = success"));
    EXPECT_EQ(Count(draw, "glDrawElementsBaseVertex,"), 1u);
    EXPECT_EQ(Count(draw, "HasError()"), 0u);
    EXPECT_EQ(draw.find("glGet"), std::string::npos);
    EXPECT_EQ(draw.find("glIsEnabled"), std::string::npos);
}

TEST(DiagnosticAttribution, LegacyPooledDrawRestoresStateBeforeCompletingCapture) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp"),
                           "bool FarVolumeGlDriver::DrawPooledTile(");
    Contains(draw, "~DiagnosticDrawResult()");
    Contains(draw, "!submitted && capture && capture->deferred_attached()");
    Contains(draw, "capture->abort()");
    Contains(draw, "diagnostic.submitted = success && restored");
    Contains(draw, "return diagnostic.submitted");
    EXPECT_LT(draw.find("diagnostic{GBufferDiagnosticCapture::Current()}"),
              draw.find("if (index_count <= 0"));
    EXPECT_LT(draw.find("FarWorldDiagnosticDraw::Write(index_count)"),
              draw.find("glDrawElementsBaseVertex,"));
    EXPECT_EQ(Count(draw, "glDrawElementsBaseVertex,"), 1u);
    EXPECT_LT(draw.find("glDrawElementsBaseVertex,"), draw.find("bindings.Restore();"));
    EXPECT_LT(draw.find("bindings.Restore();"), draw.find("diagnostic.submitted ="));
    EXPECT_LT(draw.find("glBindVertexArray(static_cast<GLuint>(saved_vao))"),
              draw.find("diagnostic.submitted ="));
}

TEST(DiagnosticAttribution, PooledAdapterRoutesBeforeLegacyErrorReads) {
    const auto draw = Body(Read("src/luminumbra_client/rendering/FarVolumeGpuBackend.cpp"),
                           "bool DrawFarVolumeGpu(");
    Contains(draw, "!(allocation->native_vao() || allocation->pooled())");
    Contains(draw,
             "driver.DrawOwnedPooledTile(allocation->pool_slot(), allocation->index_count())");
    Contains(draw, "driver.DrawPooledTile(allocation->pool_slot(), allocation->index_count())");
    EXPECT_LT(draw.find("allocation->index_count() <= 0"), draw.find("if (allocation->pooled())"));
    EXPECT_LT(draw.find("if (allocation->pooled())"),
              draw.find("if (driver.SubmissionStateOwned())"));
    EXPECT_LT(draw.find("driver.DrawPooledTile("), draw.find("if (driver.HasError())"));
}

TEST(DiagnosticAttribution, RecordDrawUsesAttributionWithoutQueries) {
    const auto source = Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp");
    const auto draw = Body(source, "bool FarVolumeGlDriver::DrawOwnedPooledTileRecord(");
    Contains(draw, "GBufferDiagnosticCapture::Current()");
    Contains(draw, "!ownership_bound_ || !record_pass_bound_");
    Contains(draw, "record_index >= pool_->uploaded_count");
    Contains(draw, "AttributedGl::Submit(\n        glDrawElementsInstancedBaseVertexBaseInstance,");
    Contains(draw, "GLsizei{1}");
    Contains(draw, "static_cast<GLuint>(record_index)");
    Before(draw, "GBufferDiagnosticCapture::Current()", "AttributedGl::Submit(");
    EXPECT_EQ(Count(draw, "HasError()"), 0u);
    EXPECT_EQ(Count(draw, "glDrawElementsInstancedBaseVertexBaseInstance,"), 1u);
    EXPECT_EQ(draw.find("glGet"), std::string::npos);
    EXPECT_EQ(draw.find("glBind"), std::string::npos);
    const auto create = Body(source, "void FarVolumeGlDriver::CreateFarDrawRecords(");
    for (const auto* entry : {"!glDrawElementsInstancedBaseVertexBaseInstance",
                              "!glVertexArrayBindingDivisor",
                              "!glMultiDrawElementsIndirect",
                              "GLAD_GL_VERSION_4_3",
                              "GL_ARB_multi_draw_indirect",
                              "!glBindBufferBase"}) {
        Contains(create, entry);
    }
    const auto upload = Body(source, "bool FarVolumeGlDriver::UploadFarDrawRecords(");
    EXPECT_EQ(Count(upload, "glNamedBufferSubData("), 2u);
    EXPECT_EQ(upload.find("glGet"), std::string::npos);
    EXPECT_EQ(upload.find("glBind"), std::string::npos);
    Contains(upload, "pool_->staged_count * sizeof(FarDrawRecord)");
    EXPECT_EQ(upload.find("glBufferData("), std::string::npos);
}

TEST(DiagnosticAttribution, FarMultiDrawUsesOneAttributedSubmissionAndOneErrorRead) {
    const auto source = Read("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp");
    const auto draw = Body(source, "bool FarVolumeGlDriver::DrawOwnedFarDrawRecords(");
    Contains(draw, "!ownership_bound_ || !record_pass_bound_");
    Contains(draw, "draw_since_error_read_");
    Contains(draw, "pool_->uploaded_commands == 0");
    Before(draw, "GBufferDiagnosticCapture::Current()", "AttributedGl::Submit(");
    Before(draw, "if (HasError())", "AttributedGl::Submit(");
    Contains(draw, "AttributedGl::Submit(glMultiDrawElementsIndirect,");
    Contains(draw, "draw_since_error_read_ = true;");
    EXPECT_EQ(Count(draw, "glMultiDrawElementsIndirect,"), 1u);
    EXPECT_EQ(Count(draw, "HasError()"), 1u);
    for (const auto* forbidden : {"glGet", "glBind", "glIsEnabled"}) {
        EXPECT_EQ(draw.find(forbidden), std::string::npos);
    }
    const auto begin = Body(source, "bool FarVolumeGlDriver::BeginFarDrawRecords(");
    Contains(begin, "GBufferDiagnosticCapture::Current()");
    const auto bind = Body(source, "bool FarVolumeGlDriver::BindFarDrawRecordPass(");
    Contains(bind, "GL_DRAW_INDIRECT_BUFFER_BINDING");
}

namespace {
// Forward producers draw into the deferred attachment's framebuffer in these tests: the
// capture needs a prior deferred plane, then leases the same color texture for contributors.
class ForwardRefusalGl : public DiagnosticAttributionGl {
protected:
    void SetUp() override {
        DiagnosticAttributionGl::SetUp();
        glGenRenderbuffers(1, &depth_);
        glBindRenderbuffer(GL_RENDERBUFFER, depth_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, 32, 32);
        glCreateVertexArrays(1, &pane_vao_);
        glGenVertexArrays(1, &quad_vao_);
        ctx_.fullscreen.scene.target = pass_.gbuffer().target;
        ctx_.fullscreen.scene.depth = RenderProbe::Depth(ctx_, depth_);
        ctx_.fullscreen.quad = RenderProbe::Quad(ctx_, quad_vao_);
        ctx_.sun.direction = glm::normalize(glm::vec3(0, -1, -1));
        ctx_.sun.color = glm::vec3(1);
        ctx_.sun.intensity = 1;
    }
    void TearDown() override {
        glDeleteVertexArrays(1, &pane_vao_);
        glDeleteVertexArrays(1, &quad_vao_);
        glDeleteRenderbuffers(1, &depth_);
        DiagnosticAttributionGl::TearDown();
    }
    std::unique_ptr<GBufferDiagnosticCapture> BeginCapture() {
        table_.clear();
        auto capture = std::make_unique<GBufferDiagnosticCapture>(targets_, table_, &forward_);
        EXPECT_TRUE(capture->attach(pass_.gbuffer(), {32, 32}));
        capture->detach();
        return capture;
    }
    // A unit-area water quad: positions at attribute 0, constant up normal.
    GLuint MakeWaterVao() {
        constexpr std::array<float, 12> vertices{-1, 0, -1, 1, 0, -1, 1, 0, 1, -1, 0, 1};
        constexpr std::array<unsigned int, 6> indices{0, 1, 2, 0, 2, 3};
        GLuint vao = 0;
        glGenVertexArrays(1, &vao);
        glGenBuffers(2, buffers_.data());
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, buffers_[0]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
        glVertexAttrib3f(1, 0, 1, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers_[1]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices.data(), GL_STATIC_DRAW);
        glBindVertexArray(0);
        return vao;
    }
    void ReleaseWaterVao(GLuint vao) {
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(2, buffers_.data());
    }
    void BindTarget() const {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(pass_.gbuffer()));
        glViewport(0, 0, 32, 32);
    }
    DiagnosticTargets forward_;
    GLuint depth_ = 0;
    GLuint pane_vao_ = 0;
    GLuint quad_vao_ = 0;
    std::array<GLuint, 2> buffers_{};
};

// The diagnostic program the water draw left bound; its identity uniform is the last write.
DiagnosticId BoundIdentity() {
    GLint program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    DiagnosticId identity{9, 9, 9, 9};
    const auto location = glGetUniformLocation(static_cast<GLuint>(program), "u_diagnosticIds");
    EXPECT_GE(location, 0);
    if (location >= 0) {
        glGetUniformuiv(static_cast<GLuint>(program), location, identity.data());
    }
    return identity;
}
} // namespace

TEST_F(ForwardRefusalGl, WaterRefusedSubmissionsRecordUnsupportedAndKeepTheOriginalDraw) {
    WaterPass water;
    water.init_shader(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT));
    ASSERT_TRUE(water.shader()->IsValid());
    // This target carries the G-buffer's depth texture, not the scene renderbuffer.
    // The water adapter refuses a declared depth that its target does not hold.
    ctx_.fullscreen.scene.depth = {};
    const GLuint vao = MakeWaterVao();
    const auto geometry = Rhi::Gl::Resources::import_geometry(*ctx_.registry, "water", vao);
    const glm::mat4 exact(1.0f);
    struct Refusal {
        const char* reason;
        glm::mat4 model;
    };
    glm::mat4 scaled = exact;
    scaled[0][0] = 2.0f;
    glm::mat4 fractional = exact;
    fractional[3][0] = 1.5f;
    glm::mat4 distant = exact;
    distant[3][1] = 3.0e9f;
    const std::array<Refusal, 3> refusals{{{"water_submission_transform_unavailable", scaled},
                                           {"water_submission_chunk_unavailable", fractional},
                                           {"water_submission_chunk_unavailable", distant}}};
    for (const auto& refusal : refusals) {
        SCOPED_TRACE(refusal.reason);
        auto capture = BeginCapture();
        WaterPassInput input;
        // The accepted item leaves a nonzero identity behind for the refused one to inherit.
        input.draw_items.push_back({exact, geometry, 6});
        input.draw_items.push_back({refusal.model, geometry, 6});
        SetEntryState(true);
        BindTarget();
        WaterDrawStats stats;
        EXPECT_NO_THROW(stats = water.execute(ctx_, input, camera_));
        // The refusal never skips the original draw nor the restore at the end of the pass.
        EXPECT_EQ(stats.water_draws, 2u);
        EXPECT_EQ(stats.water_indices, 12u);
        EXPECT_EQ(BoundIdentity(), DiagnosticId{});
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), GL_TRUE);
        EXPECT_EQ(glIsEnabled(GL_BLEND), GL_FALSE);
        GLboolean depth_mask = GL_FALSE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        EXPECT_EQ(depth_mask, GL_TRUE);
        EXPECT_FALSE(capture->complete());
        EXPECT_FALSE(table_.complete_coverage());
        Contains(table_.json(), refusal.reason);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        capture.reset();
        EXPECT_TRUE(targets_.reset());
    }
    // An exact chunk translation is not refused and leaves a real identity for its draw.
    auto capture = BeginCapture();
    WaterPassInput input;
    input.draw_items.push_back({exact, geometry, 6});
    BindTarget();
    EXPECT_EQ(water.execute(ctx_, input, camera_).water_draws, 1u);
    EXPECT_NE(BoundIdentity(), DiagnosticId{});
    EXPECT_TRUE(capture->complete());
    EXPECT_TRUE(table_.complete_coverage());
    capture.reset();
    ReleaseWaterVao(vao);
}

TEST_F(ForwardRefusalGl, WaterMissingProgramRefusesWithoutThrowingOrLeavingBlendState) {
    WaterPass water;
    water.init_shader(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT));
    water.reset_shader();
    ASSERT_FALSE(water.shader());
    const GLuint vao = MakeWaterVao();
    const auto geometry = Rhi::Gl::Resources::import_geometry(*ctx_.registry, "water", vao);
    WaterPassInput input;
    input.draw_items.push_back({glm::mat4(1.0f), geometry, 6});
    auto capture = BeginCapture();
    SetEntryState(true);
    BindTarget();
    WaterDrawStats stats;
    EXPECT_NO_THROW(stats = water.execute(ctx_, input, camera_));
    EXPECT_EQ(stats.water_draws, 0u);
    EXPECT_FALSE(capture->complete());
    Contains(table_.json(), "water_shader_unavailable");
    // The pass restores the state it changed before refusing, as every other exit does.
    EXPECT_EQ(glIsEnabled(GL_CULL_FACE), GL_TRUE);
    EXPECT_EQ(glIsEnabled(GL_BLEND), GL_FALSE);
    GLboolean depth_mask = GL_FALSE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    EXPECT_EQ(depth_mask, GL_TRUE);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    capture.reset();
    ReleaseWaterVao(vao);
}

TEST_F(ForwardRefusalGl, GlassUnavailableAccumulationRefusesSubmittedPanes) {
    ctx_.fullscreen.scene.opaque = pass_.gbuffer().position();
    const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
    const std::vector<GlassPaneItem> panes(1);
    const std::vector<GlassPaneItem> none;
    GLuint depth_reveal = 0;
    glGenTextures(1, &depth_reveal);
    glBindTexture(GL_TEXTURE_2D, depth_reveal);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, 32, 32);
    // A renderbuffer with no storage has zero size, so attaching it as the shared depth leaves the
    // OIT framebuffer incomplete on every driver.
    GLuint empty_depth = 0;
    glGenRenderbuffers(1, &empty_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, empty_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    const auto shared_depth = ctx_.fullscreen.scene.depth;
    enum class Case {
        MissingProgram,
        IncompleteTarget,
        MismatchedBorrow,
        Control,
        NoPanes
    };
    for (const auto which : {Case::MissingProgram,
                             Case::IncompleteTarget,
                             Case::MismatchedBorrow,
                             Case::Control,
                             Case::NoPanes}) {
        SCOPED_TRACE(static_cast<int>(which));
        GlassOitPass glass;
        GlassOitPassInput input{
            .glass_items = which == Case::NoPanes ? &none : &panes,
            .pane = RenderProbe::Pane(resources_, pane_vao_),
            .root_path = which == Case::MissingProgram ? root / "missing-glass-root" : root};
        if (which == Case::IncompleteTarget) {
            ctx_.fullscreen.scene.depth =
                RenderProbe::Resources::import_depth(resources_, "empty", empty_depth);
        }
        if (which == Case::MismatchedBorrow) {
            // A borrowed reveal texture of the wrong format and size is refused, and the pass falls
            // back to its own target instead of attaching it.
            glass.set_borrowed_reveal_target(
                RenderProbe::Texture(ctx_, "glass.donor", depth_reveal));
        }
        auto capture = BeginCapture();
        SetEntryState(true);
        EXPECT_NO_THROW(glass.execute_accum(ctx_, input));
        ctx_.fullscreen.scene.depth = shared_depth;
        const bool refused = which == Case::MissingProgram || which == Case::IncompleteTarget;
        EXPECT_EQ(glass.has_targets(), which == Case::Control || which == Case::MismatchedBorrow);
        EXPECT_EQ(capture->complete(), !refused);
        EXPECT_EQ(table_.complete_coverage(), !refused);
        EXPECT_EQ(table_.json().find("glass_accumulation_unavailable") != std::string::npos,
                  refused);
        if (which == Case::Control) {
            EXPECT_EQ(table_.json().find("glass_resolve_unavailable"), std::string::npos);
            const auto document = nlohmann::json::parse(table_.json());
            EXPECT_EQ(document.at("draws").size(), 1u);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        capture.reset();
        EXPECT_TRUE(targets_.reset());
        glass.destroy();
    }
    // Without a capture the same refusal paths stay silent.
    GlassOitPass glass;
    const GlassOitPassInput input{.glass_items = &panes,
                                  .pane = RenderProbe::Pane(resources_, pane_vao_),
                                  .root_path = root / "missing-glass-root"};
    EXPECT_NO_THROW(glass.execute_accum(ctx_, input));
    EXPECT_EQ(table_.json().find("glass_accumulation_unavailable"), std::string::npos);
    glDeleteTextures(1, &depth_reveal);
    glDeleteRenderbuffers(1, &empty_depth);
}

TEST_F(DiagnosticAttributionGl, CombinedProducerSetFitsTheVariantBudgetWithoutFallback) {
    const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
    struct Producer {
        const char* vertex;
        const char* fragment;
        bool geometry; // the deferred programs that also split on the distance ladder
        bool zero_ids;
    };
    // One entry per capture->variant call site, with the arguments that site passes.
    const std::array<Producer, 12> producers{{
        {"g_buffer.vert", "g_buffer.frag", true, false},
        {"instanced_mesh.vert", "g_buffer.frag", true, false},
        {"skinned_mesh.vert", "g_buffer.frag", true, false},
        {"tree_impostor.vert", "tree_impostor.frag", false, true},
        {"static_asset.vert", "static_asset.frag", false, false},
        {"plant_procgen.vert", "plant_procgen.frag", false, false},
        {"fullscreen_tri.vert", "scent_decal.frag", false, false},
        {"ssao.vert", "weather_system.frag", false, false},
        {"magical_particles.vert", "magical_particles.frag", false, false},
        {"glass_oit.vert", "glass_oit.frag", false, false},
        {"basic.vert", "waterfall.frag", false, false},
        {"water.vert", "water.frag", false, false},
    }};
    // A thirteenth producer must grow this table and, if needed, the bounded budget.
    std::size_t call_sites = 0;
    for (const auto* file : {"GBufferPass",
                             "StaticDrawPass",
                             "PlantProcgenPass",
                             "GroundDecalPass",
                             "SkyboxPass",
                             "ParticlePass",
                             "GlassOitPass",
                             "WaterfallPass",
                             "WaterPass"}) {
        call_sites +=
            Count(Read("src/luminumbra_client/rendering/passes/" + std::string(file) + ".cpp"),
                  "capture->variant(");
    }
    for (const auto* file : {"GlassDraw", "ParticleDraw", "WaterfallDraw"}) {
        call_sites +=
            Count(Read("src/luminumbra_client/rendering/rhi/gl/" + std::string(file) + ".cpp"),
                  "capture->variant(");
    }
    EXPECT_EQ(call_sites, producers.size());
    EXPECT_LE(producers.size(), GBufferDiagnosticCapture::kMaxVariants);
    for (const bool ladder : {false, true}) {
        SCOPED_TRACE(ladder);
        table_.clear();
        DiagnosticTargets forward;
        GBufferDiagnosticCapture capture(targets_, table_, &forward);
        ASSERT_TRUE(capture.attach(pass_.gbuffer(), {32, 32}));
        std::vector<std::unique_ptr<Shader>> bases;
        std::vector<Shader*> programs;
        for (const auto& producer : producers) {
            bases.push_back(std::make_unique<Shader>(
                (root / "res/shaders" / producer.vertex).string().c_str(),
                (root / "res/shaders" / producer.fragment).string().c_str()));
            ASSERT_TRUE(bases.back()->IsValid()) << producer.vertex;
            auto* program = capture.variant(
                bases.back().get(), ladder && producer.geometry, {}, producer.zero_ids);
            ASSERT_NE(program, bases.back().get()) << producer.vertex;
            ASSERT_TRUE(program->IsValid()) << producer.vertex;
            programs.push_back(program);
        }
        EXPECT_FALSE(capture.refused());
        std::sort(programs.begin(), programs.end());
        EXPECT_EQ(std::unique(programs.begin(), programs.end()), programs.end());
        // Repeated requests are cache hits, and the program count stays within the bound.
        for (std::size_t index = 0; index < producers.size(); ++index) {
            const auto& producer = producers[index];
            auto* again = capture.variant(
                bases[index].get(), ladder && producer.geometry, {}, producer.zero_ids);
            EXPECT_NE(again, bases[index].get()) << producer.vertex;
            EXPECT_TRUE(std::binary_search(programs.begin(), programs.end(), again));
        }
        EXPECT_FALSE(capture.refused());
        capture.detach();
        EXPECT_TRUE(capture.complete());
        EXPECT_TRUE(table_.complete_coverage());
        EXPECT_EQ(table_.json().find("diagnostic_shader_variant_limit"), std::string::npos);
        EXPECT_TRUE(targets_.reset());
    }
}
