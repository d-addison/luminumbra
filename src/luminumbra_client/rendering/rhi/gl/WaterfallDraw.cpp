#include "../WaterfallDraw.h"
#include "../../AttributedGl.h"
#include "../../DiagnosticDrawTable.h"
#include "../../GBufferTargets.h"
#include "../../Shader.h"
#include "../PassResources.h"
#include "../RasterState.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <charconv>
#include <glad/glad.h>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
struct WaterfallStorage {
    struct Page {
        GLuint vao = 0, vbo = 0;
        ~Page() {
            if (vao)
                glDeleteVertexArrays(1, &vao);
            if (vbo)
                glDeleteBuffers(1, &vbo);
        }
    };
    std::vector<std::unique_ptr<Page>> pages;
    std::vector<float> corners; // Of all pages so far, for a device other than OpenGL.
    std::size_t sites = 0;
};

namespace {
constexpr auto kSitesPerPage = WaterfallGeometry::kSitesPerPage;
constexpr auto kFloatsPerSite = WaterfallGeometry::kFloatsPerSite;
static_assert(kSitesPerPage * kFloatsPerSite * sizeof(float) <= 64 * 1024);
static_assert(kSitesPerPage * 12 <= std::numeric_limits<GLsizei>::max());

auto& waterfalls() {
    static thread_local ResourcePool<ResourceKind::Geometry, WaterfallStorage> pool;
    return pool;
}

// Uniforms written for every waterfall sheet. Order matches the name table.
enum SheetUniform : std::size_t {
    kSheetLiveFactor,
    kSheetCrestY,
    kSheetFootY,
    kSheetFrame,
    kSheetExtent,
};
constexpr std::array<const char*, 5> kSheetUniformNames{
    "u_live_factor", "u_crest_y", "u_foot_y", "u_sheet_frame", "u_sheet_extent"};
static_assert(kSheetExtent + 1 == kSheetUniformNames.size());

const auto& sheet_locations(WaterfallBindings& cache, ProgramHandle program) {
    if (cache.program != program) {
        const auto name = Gl::program_name(program);
        for (std::size_t i = 0; i < kSheetUniformNames.size(); ++i)
            cache.locations[i] = glGetUniformLocation(name, kSheetUniformNames[i]);
        cache.program = program;
    }
    return cache.locations;
}

} // namespace

WaterfallGeometry::WaterfallGeometry() = default;
WaterfallGeometry::~WaterfallGeometry() {
    reset();
}
void WaterfallGeometry::reset() {
    pending_.reset();
    if (auto* device = PassResources::owner(handle_))
        device->release(handle_);
    else if (handle_)
        waterfalls().retire(handle_);
    handle_ = {};
}

void WaterfallGeometry::begin(std::size_t sites) {
    reset();
    if (!sites)
        return;
    if (sites > static_cast<std::size_t>(std::numeric_limits<GLint>::max()) / 12)
        throw std::length_error("Waterfall geometry exceeds addressable size");
    pending_ = std::make_unique<WaterfallStorage>();
    pending_->sites = sites;
    pending_->pages.reserve(1 + (sites - 1) / kSitesPerPage);
}

void WaterfallGeometry::append(std::span<const float> vertices) {
    if (!pending_)
        throw std::logic_error("No pending waterfall geometry");
    // OpenGL keeps whole pages. Other devices gather the corners and make one mesh.
    const auto given =
        pending_->pages.size() * kSitesPerPage + pending_->corners.size() / kFloatsPerSite;
    const auto remaining = pending_->sites - given;
    if (vertices.size() != std::min(remaining, kSitesPerPage) * kFloatsPerSite)
        throw std::length_error("Invalid waterfall page size");
    if (auto* device = PassResources::current()) {
        auto& corners = pending_->corners;
        corners.insert(corners.end(), vertices.begin(), vertices.end());
        if (corners.size() < pending_->sites * kFloatsPerSite)
            return;
        handle_ = device->create_mesh(MeshShape::LitTriangles, corners);
        pending_.reset();
        if (!handle_)
            throw std::runtime_error("Could not allocate waterfall geometry");
        return;
    }
    constexpr int kFloatsPerVertex = 6;
    auto owner = std::make_unique<WaterfallStorage::Page>();
    auto& page = *owner;
    const auto bytes = static_cast<GLsizeiptr>(vertices.size_bytes());
    glGenVertexArrays(1, &page.vao);
    glGenBuffers(1, &page.vbo);
    if (page.vao == 0 || page.vbo == 0)
        throw std::runtime_error("Could not allocate waterfall geometry");
    glBindVertexArray(page.vao);
    glBindBuffer(GL_ARRAY_BUFFER, page.vbo);

    glBufferData(GL_ARRAY_BUFFER, bytes, nullptr, GL_STATIC_DRAW);
    GLint allocated = 0;
    glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &allocated);
    if (allocated != bytes) {
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        throw std::runtime_error("Could not allocate waterfall vertex storage");
    }
    glBufferSubData(GL_ARRAY_BUFFER, 0, bytes, vertices.data());
    // location 0 = aPos, location 1 = aNormal (basic.vert layout).
    glVertexAttribPointer(
        0, 3, GL_FLOAT, GL_FALSE, kFloatsPerVertex * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          kFloatsPerVertex * sizeof(float),
                          reinterpret_cast<void*>(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    Gl::label_gl_object(GL_VERTEX_ARRAY, page.vao, "waterfall.sheet_vao");
    Gl::label_gl_object(GL_BUFFER, page.vbo, "waterfall.sheet_vbo");

    pending_->pages.push_back(std::move(owner));
    if (remaining <= kSitesPerPage) {
        const auto name = pending_->pages.front()->vao;
        handle_ = waterfalls().insert(name, std::move(pending_));
    }
}

void WaterfallGeometry::update(std::size_t site, std::span<const float, kFloatsPerSite> vertices) {
    if (auto* device = PassResources::owner(handle_)) {
        if (!device->write(handle_, site * kFloatsPerSite, vertices) &&
            device == PassResources::current())
            throw std::out_of_range("Invalid waterfall site");
        return;
    }
    const auto* storage = waterfalls().find(handle_);
    if (!storage || site >= storage->sites)
        throw std::out_of_range("Invalid waterfall site");
    const auto offset = (site % kSitesPerPage) * vertices.size_bytes();
    glBindBuffer(GL_ARRAY_BUFFER, storage->pages[site / kSitesPerPage]->vbo);
    glBufferSubData(GL_ARRAY_BUFFER,
                    static_cast<GLintptr>(offset),
                    static_cast<GLsizeiptr>(vertices.size_bytes()),
                    vertices.data());
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

bool Gl::draw_waterfalls(const WaterfallDraw& draw) {
    const auto* storage = waterfalls().find(draw.geometry);
    if (!storage || draw.submitted.size() != storage->sites ||
        draw.sheets.size() > storage->sites || !program_name(draw.program) ||
        !draw.diagnostic_source || draw.diagnostic_source->handle() != draw.program)
        return false;
    // The pass supplies only live sites, in strictly increasing baked order.
    std::size_t next = 0;
    for (const auto& sheet : draw.sheets) {
        if (sheet.index < next || sheet.index >= storage->sites)
            return false;
        next = sheet.index + 1;
    }
    const auto target = Resources::name(draw.resources, draw.target);
    Extent extent = draw.extent;
    GLuint color = 0;
    if (draw.window ? static_cast<bool>(draw.target)
                    : (!color_attachment(target, 0, extent, color) ||
                       extent.width != draw.extent.width || extent.height != draw.extent.height))
        return false;
    const auto& ordinary = sheet_locations(draw.bindings, draw.program);
    if (std::any_of(ordinary.begin(), ordinary.end(), [](int location) { return location < 0; }))
        return false;
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(0, 0, static_cast<GLsizei>(extent.width), static_cast<GLsizei>(extent.height));
    // Save GL state we toggle so it is restored exactly afterwards.
    const GLboolean blend_was = glIsEnabled(GL_BLEND);
    const GLboolean cull_was = glIsEnabled(GL_CULL_FACE);
    const GLboolean depth_was = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean poly_off_was = glIsEnabled(GL_POLYGON_OFFSET_FILL);

    auto program = draw.program;
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        if (!draw.sheets.empty()) {
            diagnostic_attachment.emplace(
                target, color, DiagnosticExtent{extent.width, extent.height});
            program = capture->variant(draw.diagnostic_source, false)->handle();
        }
    }
    bind_program(program);
    draw.write(program);
    WaterfallBindings diagnostic;
    const auto& sheet_loc =
        program == draw.program ? ordinary : sheet_locations(diagnostic, program);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    // Self-sufficient: don't rely on the water pass leaving the test on. The veil is
    // translucent, so it writes no depth.
    DepthState{DepthCompare::Greater, false, true}.Restore();
    glDisable(GL_CULL_FACE); // double-sided sheet
    // The sheet hugs the cliff face the river carved (same surface WaterPass/terrain
    // draws), so pull it slightly toward the camera in depth to avoid z-fighting /
    // being hidden behind the toe of the drop.
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.0f, 1.0f);

    auto sheets = draw.sheets;
    std::size_t end = 0;
    for (const auto& page : storage->pages) {
        glBindVertexArray(page->vao);
        end += kSitesPerPage;
        while (!sheets.empty() && sheets.front().index < end) {
            const auto& [i, uniforms] = sheets.front();
            sheets = sheets.subspan(1);
            glUniform1f(sheet_loc[kSheetLiveFactor], uniforms.live_factor);
            glUniform1f(sheet_loc[kSheetCrestY], uniforms.crest_y);
            glUniform1f(sheet_loc[kSheetFootY], uniforms.foot_y);
            glUniform4fv(sheet_loc[kSheetFrame], 1, &uniforms.frame.x);
            glUniform3fv(sheet_loc[kSheetExtent], 1, &uniforms.extent.x);
            if (auto* capture = GBufferDiagnosticCapture::Current()) {
                // Separate the original six-vertex sheet and pool ranges in capture
                // so pool-only coverage cannot certify a visible falling sheet.
                // Two subranges replace the original draw; no geometry is replayed.

                constexpr std::string_view prefix = "waterfall/sheet-pool/";
                constexpr std::string_view suffix = "/pool";
                std::array<char, 64> key{};
                auto* digits = std::copy(prefix.begin(), prefix.end(), key.data());
                auto* tail = std::to_chars(digits, key.data() + key.size() - suffix.size(), i).ptr;
                for (GLint part = 0; part < 2; ++part) {
                    if (part == 1)
                        tail = std::copy(suffix.begin(), suffix.end(), tail);
                    const std::string_view mesh_key(key.data(),
                                                    static_cast<std::size_t>(tail - key.data()));
                    capture->write_current({.mesh_path = {},
                                            .shader_variant = "waterfall",
                                            .chunk = {},
                                            .lod = 0,
                                            .ownership = DiagnosticOwnership::Live,
                                            .pass = DiagnosticPass::Forward,
                                            .provenance = DiagnosticProvenance::Mesh,
                                            .generated_mesh = mesh_key});
                    const auto submit_arrays = glDrawArrays;
                    Luminumbra::Rendering::AttributedGl::Submit(
                        submit_arrays,
                        static_cast<GLenum>(GL_TRIANGLES),
                        static_cast<GLint>((i % kSitesPerPage) * 12) + part * 6,
                        6);
                }

            } else {
                // 12 verts/site: the vertical sheet (0..5) + the horizontal plunge-pool quad
                // (6..11).
                Luminumbra::Rendering::AttributedGl::Submit(
                    glDrawArrays,
                    static_cast<GLenum>(GL_TRIANGLES),
                    static_cast<GLint>((i % kSitesPerPage) * 12),
                    12);
            }
            draw.submitted[i] = 1;
        }
    }
    glBindVertexArray(0);

    // Restore GL state: depth writes on, cull/blend/depth-test/poly-offset as they were.
    DepthState{DepthCompare::Greater, true, depth_was != GL_FALSE}.Restore();
    glPolygonOffset(0.0f, 0.0f);
    if (poly_off_was)
        glEnable(GL_POLYGON_OFFSET_FILL);
    else
        glDisable(GL_POLYGON_OFFSET_FILL);
    if (cull_was)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
    if (blend_was)
        glEnable(GL_BLEND);
    else
        glDisable(GL_BLEND);

    return true;
}
} // namespace Luminumbra::Rendering::Rhi
