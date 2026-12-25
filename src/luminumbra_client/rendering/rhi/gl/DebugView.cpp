#include "../DebugView.h"
#include "../../AttributedGl.h"
#include "../../Camera.h"
#include "../../DiagnosticDrawTable.h"
#include "../../GBufferTargets.h"
#include "../../PassShaderLayouts.h"
#include "../../RenderContext.h"
#include "../../Shader.h"
#include "../../passes/DebugViewPass.h"
#include "../Device.h"
#include "../DiagnosticTargets.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../ReadPixels.h"
#include "../Replay.h"
#include "../SceneDraw.h"
#include "InspectorImage.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <exception>
#include <glad/glad.h>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

using Pass = DebugViewPass;
using enum Pass::Mode;

namespace {
Pass::Controls& controls() {
    return Pass::controls();
}

std::string overlay_status(int view, bool available) {
    std::string status(Pass::contribution_legend(view));
    status +=
        available
            ? (Pass::replay_mode(view) ? "; magenta hatch=unavailable producer or replay target."
               : DiagnosticContributions::surface_mode(view)
                   ? "; magenta=raw NaN/Inf; yellow=invalid weights; hatch=unavailable/sky. "
                     "G-buffer producers only; detail blur excluded from mip scale."
                   : "; magenta hatch=unsupported/unavailable/sky; magenta=NaN, cyan=Inf. "
                     "Deferred surface only; forward/sky/shadow contributors unsupported.")
            : "; overlay shader unavailable: solid magenta error sentinel";
    return status;
}

// What the inspector says about the selected pixel of the replay. OpenGL asks its shader.
std::string overdraw_count(TextureHandle plane, const DiagnosticExtent& extent) {
    const auto& control = controls();
    const bool inside = Pass::contribution_extent(extent.width, extent.height) && control.x >= 0 &&
                        control.y >= 0 && static_cast<std::uint32_t>(control.x) < extent.width &&
                        static_cast<std::uint32_t>(control.y) < extent.height;
    auto* device = PassResources::owner(plane);
    if (!inside || !device) {
        return "Overdraw count unavailable (producer, target or selected pixel)";
    }
    const std::size_t width = extent.width;
    std::vector<std::array<float, 4>> texels(width * extent.height);
    if (!device->read(plane, 0, std::as_writable_bytes(std::span(texels)))) {
        return "Overdraw count unavailable (producer, target or selected pixel)";
    }
    // Rows are counted from the top on the screen and from the bottom in the image.
    const auto row = extent.height - 1U - static_cast<std::size_t>(control.y);
    const float count = texels[row * width + static_cast<std::size_t>(control.x)][0];
    return count >= 16.0f
               ? "Overdraw count >=16 (saturated); depth test OFF"
               : "Overdraw count " + std::to_string(static_cast<int>(count)) + "; depth test OFF";
}

bool matches_image(GLuint image, const DiagnosticExtent& extent) {
    if (!image || !glIsTexture(image)) {
        return false;
    }
    GLint target = 0;
    glGetTextureParameteriv(image, GL_TEXTURE_TARGET, &target);
    if (target != GL_TEXTURE_2D) {
        return false;
    }
    GLint width = 0, height = 0;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
    return width > 0 && height > 0 && static_cast<GLuint>(width) == extent.width &&
           static_cast<GLuint>(height) == extent.height;
}

nlohmann::json JoinRecord(const nlohmann::json& table, const DiagnosticId& id) {
    if (!ValidDiagnosticId(id) || id[0] == 0 || !table.is_object() || !table.contains("draws") ||
        !table.contains("meshes") || !table["draws"].is_array() || !table["meshes"].is_array() ||
        table.value("schema", nlohmann::json{}) != 1 || table["draws"].size() > 65536 ||
        table["meshes"].size() > 65536 || id[0] > table["draws"].size() ||
        id[1] > table["meshes"].size()) {
        return {};
    }
    const auto& draw = table["draws"][id[0] - 1];
    const auto& mesh = table["meshes"][id[1] - 1];
    if (!draw.is_object() || !mesh.is_object() || !draw.contains("supported") ||
        !draw["supported"].is_boolean() || !draw.contains("shader_variant") ||
        !draw["shader_variant"].is_string() || !draw.contains("chunk") ||
        !draw["chunk"].is_array() || draw["chunk"].size() != 3 || !mesh.contains("path") ||
        !mesh["path"].is_string() || !mesh.contains("provenance") ||
        !mesh["provenance"].is_number_unsigned()) {
        return {};
    }
    for (const auto& axis : draw["chunk"]) {
        if (!axis.is_number_integer() || axis < std::numeric_limits<std::int32_t>::min() ||
            axis > std::numeric_limits<std::int32_t>::max()) {
            return {};
        }
    }
    const nlohmann::json missing;
    if (draw.value("id", missing) != id[0] || draw.value("mesh", missing) != id[1] ||
        draw.value("lod", missing) != id[2] || mesh.value("id", missing) != id[1] ||
        draw.value("ownership", missing) != (id[3] & 255U) ||
        draw.value("pass", missing) != (id[3] >> 8U)) {
        return {};
    }
    return {{"draw", draw}, {"mesh", mesh}};
}

struct InspectorStorageBinding {
    GLint storage = 0;
    GLint indexed_storage = 0;
    GLint64 storage_start = 0;
    GLint64 storage_size = 0;
    InspectorStorageBinding() {
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &indexed_storage);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 7, &storage_start);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 7, &storage_size);
    }
    ~InspectorStorageBinding() {
        if (indexed_storage != 0 && storage_size > 0) {
            glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                              7,
                              static_cast<GLuint>(indexed_storage),
                              static_cast<GLintptr>(storage_start),
                              static_cast<GLsizeiptr>(storage_size));
        } else {
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, static_cast<GLuint>(indexed_storage));
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(storage));
    }
};

// Snapshot operations affect six texture units and one SSBO binding only.
struct InspectorBindings {
    InspectorStorageBinding storage_binding;
    GLint framebuffer = 0;
    std::array<GLfloat, 4> viewport{};
    GLint program = 0;
    GLint vao = 0;
    GLint active = 0;
    GLint texture_buffer = 0;
    std::array<GLint, 6> textures{};
    std::array<GLint, 2> polygon{};
    std::array<GLboolean, 4> color_mask{};
    static constexpr std::array<GLenum, 6> capabilities = {GL_DEPTH_TEST,
                                                           GL_CULL_FACE,
                                                           GL_RASTERIZER_DISCARD,
                                                           GL_DITHER,
                                                           GL_FRAMEBUFFER_SRGB,
                                                           GL_COLOR_LOGIC_OP};
    static constexpr std::array<GLenum, 2> indexed_capabilities = {GL_BLEND, GL_SCISSOR_TEST};
    std::array<GLboolean, capabilities.size()> enabled{};
    std::array<GLboolean, indexed_capabilities.size()> indexed_enabled{};
    InspectorBindings() {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        glGetFloati_v(GL_VIEWPORT, 0, viewport.data());
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_TEXTURE_BUFFER_BINDING, &texture_buffer);
        glGetIntegerv(GL_POLYGON_MODE, polygon.data());
        glGetBooleani_v(GL_COLOR_WRITEMASK, 0, color_mask.data());
        for (std::size_t index = 0; index < textures.size(); ++index) {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
            glGetIntegerv(index == 5 ? GL_TEXTURE_BINDING_BUFFER : GL_TEXTURE_BINDING_2D,
                          &textures[index]);
        }
        for (std::size_t index = 0; index < capabilities.size(); ++index) {
            enabled[index] = glIsEnabled(capabilities[index]);
        }
        for (std::size_t index = 0; index < indexed_capabilities.size(); ++index) {
            indexed_enabled[index] = glIsEnabledi(indexed_capabilities[index], 0);
        }
    }
    ~InspectorBindings() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(framebuffer));
        glViewportIndexedf(0, viewport[0], viewport[1], viewport[2], viewport[3]);
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        glBindVertexArray(static_cast<GLuint>(vao));
        glBindBuffer(GL_TEXTURE_BUFFER, static_cast<GLuint>(texture_buffer));
        for (std::size_t index = 0; index < textures.size(); ++index) {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
            glBindTexture(index == 5 ? GL_TEXTURE_BUFFER : GL_TEXTURE_2D,
                          static_cast<GLuint>(textures[index]));
        }
        glActiveTexture(static_cast<GLenum>(active));
        glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygon[0]));
        glColorMaski(0, color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
        for (std::size_t index = 0; index < capabilities.size(); ++index) {
            if (enabled[index] == GL_TRUE) {
                glEnable(capabilities[index]);
            } else {
                glDisable(capabilities[index]);
            }
        }
        for (std::size_t index = 0; index < indexed_capabilities.size(); ++index) {
            if (indexed_enabled[index] == GL_TRUE) {
                glEnablei(indexed_capabilities[index], 0);
            } else {
                glDisablei(indexed_capabilities[index], 0);
            }
        }
    }
};
} // namespace

namespace {
// An image of a diagnostic on a device other than OpenGL.
class DeviceImage {
public:
    DeviceImage() = default;
    DeviceImage(const DeviceImage&) = delete;
    DeviceImage& operator=(const DeviceImage&) = delete;
    ~DeviceImage() {
        reset();
    }
    void reset() {
        if (auto* device = PassResources::owner(image_)) {
            device->release(image_);
        }
        image_ = {};
    }
    // The contents start undefined.
    bool create(const DiagnosticExtent& extent, StorageFormat format, const char* label) {
        reset();
        auto* device = PassResources::current();
        if (!device) {
            return false;
        }
        image_ = device->create_texture({.width = extent.width,
                                         .height = extent.height,
                                         .format = format,
                                         .min_filter = SamplerFilter::Nearest,
                                         .mag_filter = SamplerFilter::Nearest,
                                         .wrap_s = SamplerWrap::ClampToEdge,
                                         .wrap_t = SamplerWrap::ClampToEdge},
                                        label);
        return static_cast<bool>(image_);
    }
    // Four bytes for each texel, bottom row first, as every image of the renderer.
    template<class Texels>
    bool fill(const DiagnosticExtent& extent, const Texels& texels, const char* label) {
        if (create(extent, StorageFormat::RGBA8Unorm, label) &&
            !PassResources::current()->write(image_, 0, 0, std::as_bytes(std::span(texels)))) {
            reset();
        }
        return static_cast<bool>(image_);
    }
    TextureHandle handle() const {
        return image_;
    }

private:
    TextureHandle image_;
};
} // namespace

struct DebugView::Snapshot {
    std::unique_ptr<Shader> shader;
    DiagnosticTargets targets;
    // Separate last-contributor IDs; each lazy target is bounded to 16M pixels.
    DiagnosticTargets contributors;
    DiagnosticDrawTable draws;
    nlohmann::json table;
    Gl::InspectorImage snapshot_view;
    Gl::InspectorImage zoom_view;
    GLuint metadata = 0;
    GLuint metadata_texture = 0;
    GLuint sample_buffer = 0;
    GLuint sample_fbo = 0;
    GLuint sample_texture = 0;
    bool ready = false;
    bool identity_complete = false;
    bool images_ready = false;
    bool inspect_requested = false;
    bool freeze_requested = false;
    std::array<GLuint, 3> images{}; // normal/material, albedo, hardware depth; one frame only.
    std::uint64_t frame = 0;
    std::array<float, 16> view{};
    std::array<float, 16> projection{};
    // Without OpenGL the planes live on the CPU, at most 16 bytes of identity and, while the
    // inspector is open, 12 bytes of surface for each of 16M pixels.
    std::vector<DiagnosticId> ids;
    std::vector<DiagnosticId> records;
    std::vector<unsigned char> normals;
    std::vector<unsigned char> albedo;
    std::vector<float> depths;
    DeviceImage identity;
    DeviceImage frozen;
    DeviceImage zoom;
    int identity_view = None;
    bool upload(const std::vector<DiagnosticId>& records);
    bool read_identities(const std::vector<DiagnosticId>& table_records);
    std::array<unsigned char, 4> identity_color(int view, const DiagnosticId& id) const;
    TextureHandle identity_image(int view);
    bool inspect(std::size_t x, std::size_t y, InspectorPixel& pixel);
    // Zoom target only: the bounded sample buffer survives so later inspections still work.
    void reset_zoom() {
        zoom_view.reset();
        zoom.reset();
        if (sample_fbo != 0) {
            glDeleteFramebuffers(1, &sample_fbo);
        }
        if (sample_texture != 0) {
            glDeleteTextures(1, &sample_texture);
        }
        sample_fbo = 0;
        sample_texture = 0;
    }
    void reset_sample() {
        if (sample_buffer != 0) {
            glDeleteBuffers(1, &sample_buffer);
        }
        sample_buffer = 0;
        reset_zoom();
    }
    // Retained AOV copies (up to 448 MiB with the identity target); the identity snapshot stays.
    void release_images() {
        snapshot_view.reset();
        zoom_view.reset();
        if (!normals.empty()) {
            frozen.reset();
            zoom.reset();
            normals = {};
            albedo = {};
            depths = {};
            images_ready = false;
        }
        if (!images[0]) {
            return;
        }
        glDeleteTextures(static_cast<GLsizei>(images.size()), images.data());
        images.fill(0);
        images_ready = false;
    }
    ~Snapshot() {
        if (metadata != 0) {
            glDeleteBuffers(1, &metadata);
        }
        if (metadata_texture != 0) {
            glDeleteTextures(1, &metadata_texture);
        }
        reset_sample();
        release_images();
    }
};

// Shows the draw table to the snapshot shader.
bool DebugView::Snapshot::upload(const std::vector<DiagnosticId>& records) {
    InspectorBindings bindings;
    if (metadata == 0) {
        glGenBuffers(1, &metadata);
    }
    if (metadata_texture == 0) {
        glGenTextures(1, &metadata_texture);
    }
    if (metadata == 0 || metadata_texture == 0) {
        return false;
    }
    glBindBuffer(GL_TEXTURE_BUFFER, metadata);
    Gl::label_gl_object(GL_BUFFER, metadata, "debug_view_pass.snapshot.metadata");
    // A failed replacement must never pass the size check using an older store.
    glBufferData(GL_TEXTURE_BUFFER, 0, nullptr, GL_STATIC_DRAW);
    GLint64 metadata_bytes = -1;
    glGetBufferParameteri64v(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &metadata_bytes);
    if (metadata_bytes != 0) {
        return false;
    }
    glBufferData(GL_TEXTURE_BUFFER,
                 static_cast<GLsizeiptr>(records.size() * sizeof(DiagnosticId)),
                 records.data(),
                 GL_STATIC_DRAW);
    metadata_bytes = -1;
    glGetBufferParameteri64v(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &metadata_bytes);
    if (metadata_bytes != static_cast<GLint64>(records.size() * sizeof(DiagnosticId))) {
        return false;
    }
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_BUFFER, metadata_texture);
    Gl::label_gl_object(GL_TEXTURE, metadata_texture, "debug_view_pass.snapshot.metadata_texture");
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, metadata);
    return true;
}

// The same without OpenGL, whose draws cannot fill the pixel inspector's record. The planes are
// read once for each snapshot instead, and views() colors them.
bool DebugView::Snapshot::read_identities(const std::vector<DiagnosticId>& table_records) {
    const auto extent = targets.extent();
    auto* device = PassResources::owner(targets.image());
    ids.resize(static_cast<std::size_t>(extent.width) * extent.height);
    records = table_records;
    identity_view = None;
    return device && device->read(targets.image(), 0, std::as_writable_bytes(std::span(ids)));
}

// The colors of identityColor() in debug_view.frag. An alpha of zero asks for the hatch.
std::array<unsigned char, 4> DebugView::Snapshot::identity_color(int view,
                                                                 const DiagnosticId& id) const {
    if (id[0] == 0 || id[0] >= records.size() / 2 || records[id[0] * std::size_t{2}] != id) {
        return {};
    }
    const auto& [chunk, kind, provenance, unused] = records[id[0] * std::size_t{2} + 1];
    if (kind == 0) {
        return {};
    }
    const auto hashed = [](std::uint32_t value) {
        const auto hash = Pass::hash_id(value);
        return std::array<unsigned char, 4>{static_cast<unsigned char>(hash),
                                            static_cast<unsigned char>(hash >> 8U),
                                            static_cast<unsigned char>(hash >> 16U),
                                            255};
    };
    const auto shade = [](const glm::vec3& color) {
        const auto bytes = glm::round(color * 255.0f);
        return std::array<unsigned char, 4>{static_cast<unsigned char>(bytes.r),
                                            static_cast<unsigned char>(bytes.g),
                                            static_cast<unsigned char>(bytes.b),
                                            255};
    };
    switch (view) {
        case DrawId:
            return hashed(id[0]);
        case MeshId:
            return hashed(id[1]);
        case Lod:
            return hashed(id[2] + 1U);
        case Chunk:
            return hashed(chunk);
        case Producer: {
            static const std::array<glm::vec3, 5> colors = {glm::vec3(0.7f, 0.4f, 0.1f),
                                                            glm::vec3(0.1f, 0.8f, 0.9f),
                                                            glm::vec3(0.2f, 0.8f, 0.2f),
                                                            glm::vec3(0.9f, 0.8f, 0.2f),
                                                            glm::vec3(0.3f, 0.3f, 1.0f)};
            if (kind > colors.size()) {
                return {};
            }
            const auto owner = id[3] & 255U;
            return shade(colors[kind - 1] * (owner == 1U ? 1.0f : owner == 2U ? 0.7f : 0.45f));
        }
        default:
            return provenance == 1U   ? hashed(id[1])
                   : provenance == 2U ? shade({1.0f, 0.4f, 0.05f})
                   : provenance == 3U ? shade({0.1f, 0.4f, 1.0f})
                                      : std::array<unsigned char, 4>{};
    }
}

// The picture of one identity view, made when somebody first looks at it.
TextureHandle DebugView::Snapshot::identity_image(int view) {
    if (!ready || ids.empty()) {
        return {};
    }
    if (identity_view != view || !identity.handle()) {
        std::vector<std::array<unsigned char, 4>> colors(ids.size());
        std::ranges::transform(
            ids, colors.begin(), [&](const auto& id) { return identity_color(view, id); });
        const auto extent = targets.extent();
        identity_view = identity.fill(extent, colors, "debug_view_pass.identity") ? view : None;
    }
    return identity.handle();
}

class DebugView::Frame {
public:
    explicit Frame(DebugView& pass)
        : pass_(pass)
        , capture_(std::make_unique<GBufferDiagnosticCapture>(
              pass.m_snapshot->targets, pass.m_snapshot->draws, &pass.m_snapshot->contributors)) {}
    ~Frame() {
        if (capture_) {
            if (!without_opengl()) {
                AttributedGl::UseProgram(glUseProgram, 0U);
            }
            controls().status = controls().result = "Snapshot aborted";
        }
    }
    void finish(const RenderContext& ctx) {
        if (!capture_) {
            return;
        }
        const bool ready = capture_->snapshot_ready();
        pass_.m_snapshot->identity_complete = capture_->complete();
        // Retire the current variant before deletion so the gather saves a valid binding.
        if (!without_opengl()) {
            AttributedGl::UseProgram(glUseProgram, 0U);
        }
        capture_.reset();
        if (!ready) {
            controls().status = controls().result =
                "Snapshot refused: incomplete or unsupported coverage";
            return;
        }
        try {
            pass_.finish_frame(ctx);
        } catch (const std::exception&) {
            controls().status = "Snapshot unavailable";
            pass_.m_snapshot->ready = false;
            pass_.m_snapshot->release_images();
            controls().frozen = false;
        }
    }

private:
    DebugView& pass_;
    std::unique_ptr<GBufferDiagnosticCapture> capture_;
};

std::string DebugView::join(std::string_view table, const DiagnosticId& id) {
    // The producing registry caps its schema-1 JSON at 16 MiB.
    if (table.size() > 16 * 1024 * 1024) {
        return {};
    }
    const auto document = nlohmann::json::parse(table, nullptr, false);
    if (document.is_discarded()) {
        return {};
    }
    const auto record = JoinRecord(document, id);
    return record.is_null() ? std::string{} : record.dump();
}

void DebugView::release_if_disabled() {
    if (m_snapshot && !controls().enabled && !controls().wireframe) {
        Pass::invalidate_selection(controls());
        controls().status = "Identity diagnostics disabled";
        m_snapshot.reset();
    }
}

struct DebugView::SurfaceState {
    struct Variant {
        const Shader* source = nullptr;
        std::uint64_t generation = 0;
        bool ladder = false;
        std::unique_ptr<Shader> shader;
    };
    // Three vertex stages times two backends; no unbounded per-frame cache.
    std::array<Variant, 6> variants{};
    GLuint texture = 0;
    std::unique_ptr<ReplayStateAccess> replay_access;
    std::unique_ptr<ReplayStateGuard> replay_guard;
    DiagnosticExtent extent{};
    int view = None;
    GLuint framebuffer = 0;
    GLint buffer_count = 0;
    std::array<GLenum, 32> buffers{};
    std::array<GLboolean, 4> mask{};
    GLboolean blend = GL_FALSE;
    bool attached = false;
    bool ready = false;
    bool supported = false;
    // Without OpenGL every draw to this target adds the image to its own outputs.
    DeviceImage image;
    TargetHandle target;

    ~SurfaceState() {
        detach();
        if (texture != 0) {
            glDeleteTextures(1, &texture);
        }
    }
    bool storage(const DiagnosticExtent& requested) {
        if (!Pass::contribution_extent(requested.width, requested.height)) {
            return false;
        }
        if (texture != 0 && extent.width == requested.width && extent.height == requested.height) {
            return true;
        }
        GLint maximum = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum);
        if (maximum <= 0 || requested.width > static_cast<unsigned int>(maximum) ||
            requested.height > static_cast<unsigned int>(maximum)) {
            return false;
        }
        // RGBA32F, <=16M pixels / 256 MiB; transactional resize peaks at 512 MiB.
        GLuint replacement = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &replacement);
        Gl::label_gl_object(GL_TEXTURE, replacement, "debug_view_pass.replacement");
        if (replacement == 0) {
            return false;
        }
        glTextureStorage2D(replacement,
                           1,
                           GL_RGBA32F,
                           static_cast<GLsizei>(requested.width),
                           static_cast<GLsizei>(requested.height));
        glTextureParameteri(replacement, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(replacement, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLint allocated = 0;
        glGetTextureLevelParameteriv(replacement, 0, GL_TEXTURE_WIDTH, &allocated);
        if (allocated != static_cast<GLint>(requested.width)) {
            glDeleteTextures(1, &replacement);
            return false;
        }
        if (texture != 0) {
            glDeleteTextures(1, &texture);
        }
        texture = replacement;
        extent = requested;
        return true;
    }
    void attach_image(const DiagnosticExtent& requested, const GBuffer& gbuffer) {
        if (attached || !gbuffer.owner || !gbuffer.owner->valid(gbuffer.target) ||
            !Pass::contribution_extent(requested.width, requested.height)) {
            return;
        }
        const bool kept = PassResources::owner(image.handle()) == PassResources::current() &&
                          extent.width == requested.width && extent.height == requested.height;
        if (!kept && !image.create(requested, StorageFormat::RGBA32F, "debug_view_pass.surface")) {
            return;
        }
        extent = requested;
        target = gbuffer.target;
        attached = supported = PassResources::current()->clear(image.handle(), 0.0f);
    }
    bool writes(ProgramHandle program) const {
        return std::ranges::any_of(variants, [&](const Variant& entry) {
            return entry.shader && entry.shader->IsValid() && entry.shader->handle() == program;
        });
    }
    // Whether the next draws write the plane. A device other than OpenGL asks writes().
    static void mask_plane(GLboolean open) {
        if (!without_opengl()) {
            glColorMaski(6, open, open, open, open);
        }
    }
    void attach(const RenderContext& ctx, const GBuffer& gbuffer) {
        ready = false;
        supported = false;
        if (without_opengl()) {
            attach_image({ctx.internal_w(), ctx.internal_h()}, gbuffer);
            return;
        }
        const auto framebuffer_name = Gl::Resources::name(gbuffer.owner, gbuffer.target);
        if (attached || !framebuffer_name || !glIsFramebuffer(framebuffer_name)) {
            return;
        }
        GLint bound = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
        if (static_cast<GLuint>(bound) != framebuffer_name) {
            return;
        }
        glGetIntegerv(GL_MAX_DRAW_BUFFERS, &buffer_count);
        GLint attachments = 0;
        glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &attachments);
        if (buffer_count < 7 || buffer_count > static_cast<GLint>(buffers.size()) ||
            attachments < 7) {
            return;
        }
        GLint occupied = GL_NONE;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                              &occupied);
        if (occupied != GL_NONE || !storage({ctx.internal_w(), ctx.internal_h()})) {
            return;
        }
        if (Pass::replay_mode(view)) {
            // Existing replay journal restores bindings, raster state and mutated objects,
            // including every indexed blend function/mask and separate framebuffer bindings.
            replay_access = Rhi::make_replay_state();
            replay_guard = std::make_unique<ReplayStateGuard>(*replay_access);
        }
        for (GLint index = 0; index < buffer_count; ++index) {
            GLint value = GL_NONE;
            glGetIntegerv(GL_DRAW_BUFFER0 + static_cast<GLenum>(index), &value);
            buffers[static_cast<std::size_t>(index)] = static_cast<GLenum>(value);
        }
        glGetBooleani_v(GL_COLOR_WRITEMASK, 6, mask.data());
        blend = glIsEnabledi(GL_BLEND, 6);
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, nullptr);
        framebuffer = framebuffer_name;
        attached = true;
        glFramebufferTexture2D(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, texture, 0);
        auto outputs = buffers;
        if (Pass::replay_mode(view)) {
            outputs.fill(GL_NONE); // replay can never write a production colour attachment
        }
        outputs[6] = GL_COLOR_ATTACHMENT6;
        glDrawBuffers(buffer_count, outputs.data());
        glColorMaski(6, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisablei(GL_BLEND, 6);
        if (Pass::replay_mode(view)) {
            glPolygonMode(GL_FRONT_AND_BACK, view == Overdraw ? GL_FILL : GL_LINE);
            glLineWidth(1.0f); // supported on every core-profile implementation
            DebugView::replay_depth_policy();
            if (view == Overdraw) {
                // Float32 addition is integer-exact through 2^24; larger values remain
                // saturated in the display (cap 16) and inspector, never an exact claim.
                glEnablei(GL_BLEND, 6);
                glBlendFuncSeparatei(6, GL_ONE, GL_ONE, GL_ONE, GL_ONE);
                glBlendEquationSeparatei(6, GL_FUNC_ADD, GL_FUNC_ADD);
            }
        }
        supported = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (!supported) {
            detach();
        }
    }
    void detach() {
        if (!attached) {
            return;
        }
        if (image.handle()) {
            target = {};
            attached = false;
            ready = supported;
            return;
        }
        GLint previous = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
        glDrawBuffers(buffer_count, buffers.data());
        glColorMaski(6, mask[0], mask[1], mask[2], mask[3]);
        if (blend == GL_TRUE) {
            glEnablei(GL_BLEND, 6);
        } else {
            glDisablei(GL_BLEND, 6);
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous));
        attached = false;
        ready = supported;
        replay_guard.reset();
        replay_access.reset();
    }
    Shader* variant(Shader* base, bool ladder) {
        if (!attached) {
            return base;
        }
        if (!base || !base->IsValid()) {
            supported = false;
            mask_plane(GL_FALSE);
            return base;
        }
        for (auto& entry : variants) {
            if ((entry.source == base && entry.ladder == ladder) || entry.source == nullptr) {
                if (entry.source != base || entry.generation != base->ProgramGeneration() ||
                    entry.ladder != ladder) {
                    std::vector<std::string> defines{"LUMIN_DIAG_SURFACE 1"};
                    if (ladder) {
                        defines.emplace_back("LUMINUMBRA_FAR_WORLD_LADDER 1");
                    }
                    entry.shader = std::make_unique<Shader>(base->VertexPath().c_str(),
                                                            base->FragmentPath().c_str(),
                                                            std::vector<std::string>{},
                                                            defines);
                    entry.source = base;
                    entry.generation = base->ProgramGeneration();
                    entry.ladder = ladder;
                }
                if (entry.shader && entry.shader->IsValid()) {
                    entry.shader->use();
                    // Raw-finite already emits the actual raster depth for every surviving
                    // fragment. Wire coverage needs only that alpha channel; keep the
                    // shipping G-buffer source and its scene-evidence identity intact.
                    entry.shader->setInt("u_surfaceMode", view == Wireframe ? RawFinite : view);
                    mask_plane(GL_TRUE);
                    return entry.shader.get();
                }
                break;
            }
        }
        supported = false;
        mask_plane(GL_FALSE);
        return base;
    }
};

DebugView::SurfaceFrame::SurfaceFrame(const RenderContext& ctx,
                                      const GBuffer& gbuffer,
                                      bool replay) {
    auto& control = controls();
    if (!Pass::geometry_requested() || Pass::replay_mode(Pass::geometry_view()) != replay ||
        ctx.frozen_replay || GBufferDiagnosticCapture::Current() || !control.surface_owner) {
        return;
    }
    if (control.surface_owner->m_surface && control.surface_owner->m_surface->attached) {
        return;
    }
    owner_ = control.surface_owner;
    exceptions_ = std::uncaught_exceptions();
    if (!owner_->m_surface) {
        owner_->m_surface = std::make_unique<SurfaceState>();
    }
    owner_->m_surface->view = Pass::geometry_view();
    owner_->m_surface->attach(ctx, gbuffer);
}
bool DebugView::SurfaceFrame::ready() const {
    return owner_ && owner_->m_surface && owner_->m_surface->attached;
}
bool DebugView::replaying() {
    const auto* owner = controls().surface_owner;
    return owner && owner->m_surface && owner->m_surface->attached &&
           Pass::replay_mode(owner->m_surface->view);
}
void DebugView::replay_depth_policy() {
    if (replaying() && !without_opengl()) {
        if (controls().surface_owner->m_surface->view == Overdraw) {
            glDisable(GL_DEPTH_TEST);
        } else {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_GEQUAL);
        }
        glDepthMask(GL_FALSE);
    }
}
DebugView::SurfaceFrame::~SurfaceFrame() {
    if (owner_ && owner_->m_surface) {
        if (std::uncaught_exceptions() > exceptions_) {
            owner_->m_surface->supported = false;
        }
        owner_->m_surface->detach();
    }
}
Shader* DebugView::surface_variant(Shader* base, bool ladder) {
    const auto& control = controls();
    if (Pass::geometry_requested() && control.surface_owner && control.surface_owner->m_surface) {
        return control.surface_owner->m_surface->variant(base, ladder);
    }
    return base;
}
void DebugView::unsupported_surface() {
    const auto& control = controls();
    if (Pass::geometry_requested() && control.surface_owner && control.surface_owner->m_surface &&
        control.surface_owner->m_surface->attached) {
        control.surface_owner->m_surface->supported = false;
        SurfaceState::mask_plane(GL_FALSE);
    }
}
std::optional<DebugView::SurfaceOutput> DebugView::surface_output(ProgramHandle program) {
    const auto* owner = controls().surface_owner;
    if (!owner || !owner->m_surface || !owner->m_surface->attached) {
        return std::nullopt;
    }
    const auto& surface = *owner->m_surface;
    return SurfaceOutput{.target = surface.target,
                         .plane = surface.image.handle(),
                         .writes = surface.writes(program),
                         .replay = Pass::replay_mode(surface.view),
                         .overdraw = surface.view == Overdraw};
}

bool DebugView::prepare_inspector_storage() {
    auto& control = controls();
    if (!m_snapshot) {
        m_snapshot = std::make_unique<Snapshot>();
    }
    {
        InspectorStorageBinding bindings;
        if (m_snapshot->sample_buffer == 0) {
            glGenBuffers(1, &m_snapshot->sample_buffer);
            if (m_snapshot->sample_buffer == 0) {
                control.status = control.result = "Inspector storage unavailable";
                return false;
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_snapshot->sample_buffer);
            Gl::label_gl_object(
                GL_BUFFER, m_snapshot->sample_buffer, "debug_view_pass.snapshot.sample_buffer");
            // One bounded 48-byte record is required even with inspection closed.
            const InspectorPixel empty{};
            glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(InspectorPixel), &empty, GL_STREAM_READ);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_snapshot->sample_buffer);
        GLint64 sample_bytes = 0;
        glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &sample_bytes);
        if (sample_bytes != sizeof(InspectorPixel)) {
            m_snapshot->reset_sample();
            control.status = control.result = "Inspector storage unavailable";
            return false;
        }
    }
    return true;
}

std::shared_ptr<DebugView::Frame> DebugView::begin_frame(const RenderContext& ctx) {
    auto& control = controls();
    control.surface_owner = this;
    if (m_surface) {
        m_surface->ready = false;
    }
    if (!control.inspector_open) {
        // Single pass-owned close path: no frozen preview, borrowed handle or retained AOV
        // storage outlives the inspector, whichever caller closed it. A pending request goes
        // too: replay views return below, so the live-capture cleanup would never reach it.
        control.frozen = false;
        control.inspect_requested = false;
        control.image_texture = control.zoom_texture = {};
        if (m_snapshot) {
            m_snapshot->release_images();
        }
    }
    if (control.enabled && !ctx.frozen_replay) {
        if (std::exchange(control.frame_invalidated, false)) {
            m_snapshot.reset();
        }
        const DiagnosticExtent render{ctx.internal_w(), ctx.internal_h()};
        const DiagnosticExtent output{ctx.screen_width, ctx.screen_height};
        if ((control.extent.width != 0 &&
             (control.extent.width != render.width || control.extent.height != render.height)) ||
            (control.output.width != 0 &&
             (control.output.width != output.width || control.output.height != output.height))) {
            invalidate();
        }
        control.extent = render;
        control.output = output;
    }
    if (Pass::geometry_requested()) {
        if (Pass::geometry_view() == Overdraw) {
            control.frozen = false; // Counts and selected-pixel values describe this live replay.
            control.image_texture = control.zoom_texture = {};
            control.probe_json.clear();
        }
        control.refresh = false;
        return {};
    }
    if (!control.enabled || ctx.frozen_replay) {
        return {};
    }
    if (control.frozen && m_snapshot && m_snapshot->ready && m_snapshot->images_ready) {
        if (std::exchange(control.inspect_requested, false)) {
            inspect_snapshot(ctx);
        }
        control.refresh = false;
        return {};
    }
    if (!control.refresh) {
        return {};
    }
    if (Pass::contribution_mode(control.view)) {
        // Live lighting terms need no identity capture, geometry replay or readback.
        control.refresh = false;
        return {};
    }
    if (GBufferDiagnosticCapture::Current()) {
        control.status = "Another diagnostic capture owns this frame";
        return {};
    }
    control.refresh = false;
    const bool freeze_requested = std::exchange(control.frozen, false) && control.inspector_open;
    // Admit once; storage, shader and coverage failures consume this request too.
    const bool inspect_requested = std::exchange(control.inspect_requested, false);
    control.result.clear();
    control.probe_json.clear();
    control.zoom_texture = {};
    control.image_texture = {};
    if (!m_shader || !m_shader->IsValid()) {
        control.status = "Debug shader unavailable";
        return {};
    }
    if (!m_snapshot) {
        m_snapshot = std::make_unique<Snapshot>();
    }
    m_snapshot->ready = false;
    m_snapshot->images_ready = false;
    m_snapshot->snapshot_view.reset();
    m_snapshot->zoom_view.reset();
    m_snapshot->inspect_requested = inspect_requested;
    m_snapshot->freeze_requested = freeze_requested;
    // Its fragments write a storage buffer, which only OpenGL draws can do.
    const bool opengl = !without_opengl();
    if (opengl && !m_snapshot->shader) {
        m_snapshot->shader =
            std::make_unique<Shader>(m_shader->VertexPath().c_str(),
                                     m_shader->FragmentPath().c_str(),
                                     std::vector<std::string>{},
                                     std::vector<std::string>{"LUMIN_DIAG_VIEWS 1"});
        if (!m_snapshot->shader->IsValid()) {
            control.status = "Identity shader unavailable";
            m_snapshot->shader.reset();
            return {};
        }
        if (const ExpectedLayout* layout = FindPassExpectedLayout("debug_view")) {
            auto expected = *layout;
            expected.samplers.push_back({"gIdentity", SamplerType::USampler2D, 4});
            expected.samplers.push_back({"gDrawMetadata", SamplerType::USamplerBuffer, 5});
            expected.storage_blocks.push_back({"InspectorResult", 7});
            if (!m_snapshot->shader->ValidateLayout(expected)) {
                control.status = "Identity shader layout unavailable";
                m_snapshot->shader.reset();
                return {};
            }
        }
    }
    if (opengl && !prepare_inspector_storage()) {
        return {};
    }
    m_snapshot->frame = ctx.frame_index;
    const auto view = ctx.camera ? ctx.camera->GetViewMatrix() : ctx.view;
    for (std::size_t index = 0; index < 16; ++index) {
        const auto column = static_cast<glm::length_t>(index / 4);
        const auto row = static_cast<glm::length_t>(index % 4);
        m_snapshot->view[index] = view[column][row];
        m_snapshot->projection[index] = ctx.gbuffer_projection[column][row];
    }
    if (!m_snapshot->targets.reset() || !m_snapshot->contributors.reset()) {
        control.status = control.result = "Identity attachment still leased";
        return {};
    }
    m_snapshot->draws.clear();
    return std::make_shared<Frame>(*this);
}

void DebugView::end_frame(std::shared_ptr<Frame>& frame, const RenderContext& ctx) {
    if (frame) {
        frame->finish(ctx);
        frame.reset();
    }
}

bool Gl::read_inspector_pixel(std::uint32_t buffer, DebugView::InspectorPixel& pixel) {
    using InspectorPixel = DebugView::InspectorPixel;
    if (!buffer || !glIsBuffer(buffer)) {
        return false;
    }
    GLint64 size = 0;
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &size);
    if (size < static_cast<GLint64>(sizeof(InspectorPixel))) {
        return false;
    }
    GLint previous = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(InspectorPixel), &pixel);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(previous));
    return true;
}

void DebugView::finish_frame(const RenderContext& ctx) {
    auto& control = controls();
    const bool opengl = !without_opengl();
    const auto extent = m_snapshot->targets.extent();
    control.extent = extent;
    const bool usable =
        opengl ? m_snapshot->shader->IsValid() && m_vao != 0 && m_snapshot->targets.texture() != 0
               : static_cast<bool>(m_snapshot->targets.image());
    if (control.frame_invalidated || ctx.frozen_replay || !control.enabled || !usable ||
        extent.width != ctx.internal_w() || extent.height != ctx.internal_h()) {
        control.status = "Identity attachment unavailable";
        return;
    }
    // Only on explicit refresh: <= 65,536 records / 16 MiB registry JSON.
    m_snapshot->table = nlohmann::json::parse(m_snapshot->draws.json());
    const auto& table = m_snapshot->table;
    const auto& draws = table.at("draws");
    GLint max_metadata_texels = std::numeric_limits<GLint>::max();
    if (opengl) {
        glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_metadata_texels);
    }
    if (draws.size() > 65536 || max_metadata_texels <= 0 ||
        (draws.size() + 1) * 2 > static_cast<std::size_t>(max_metadata_texels)) {
        control.status = "Draw metadata exceeds texture-buffer capacity";
        return;
    }
    // Two uvec4 entries per draw, plus zero. At most 2,097,184 bytes.
    std::vector<DiagnosticId> metadata((draws.size() + 1) * 2);
    for (std::size_t index = 0; index < draws.size(); ++index) {
        const auto* id = m_snapshot->draws.resolve(static_cast<std::uint32_t>(index + 1));
        if (!id) {
            continue;
        }
        const auto record = JoinRecord(table, *id);
        if (record.is_null()) {
            continue;
        }
        const auto& draw = record.at("draw");
        const auto& mesh = record.at("mesh");
        std::uint32_t chunk = 0;
        for (const auto& axis : draw.at("chunk")) {
            chunk = Pass::hash_id(chunk ^ static_cast<std::uint32_t>(axis.get<std::int32_t>()));
        }
        const auto kind = Pass::producer(draw.at("shader_variant").get<std::string>(),
                                         draw.at("supported").get<bool>());
        m_snapshot->identity_complete =
            m_snapshot->identity_complete && kind != Pass::ProducerKind::Unsupported;
        metadata[(index + 1) * 2] = *id;
        metadata[(index + 1) * 2 + 1] = {
            chunk, static_cast<std::uint32_t>(kind), mesh.at("provenance").get<std::uint32_t>(), 0};
    }
    if (opengl ? !m_snapshot->upload(metadata) : !m_snapshot->read_identities(metadata)) {
        control.status = "Draw metadata storage unavailable";
        return;
    }
    m_snapshot->ready = true;
    control.status = m_snapshot->identity_complete ? "Identity snapshot (complete coverage)"
                                                   : "Identity snapshot (incomplete coverage)";
    control.status += "; refresh to capture a new frame. Magenta hatch = zero / unsupported.";
    if (control.inspector_open && !retain_images(ctx)) {
        m_snapshot->release_images();
        control.frozen = false;
        control.result = "Snapshot image storage unavailable";
        return;
    }
    control.frozen = m_snapshot->freeze_requested && m_snapshot->images_ready;
    if (std::exchange(m_snapshot->inspect_requested, false)) {
        inspect_snapshot(ctx);
    }
}

bool DebugView::retain_images(const RenderContext& ctx) {
    const auto extent = m_snapshot->targets.extent();
    // Three 4-byte AOVs plus 16-byte IDs: <= 448 MiB GPU at the existing
    // 16,777,216-pixel target bound, plus bounded draw metadata. No CPU plane copy.
    if (extent.width == 0 || extent.height == 0 || extent.width > 16384 || extent.height > 16384 ||
        extent.width > 16777216U / extent.height) {
        return false;
    }
    if (without_opengl()) {
        return retain_device_images(ctx);
    }
    const std::array<GLuint, 3> sources = {
        Gl::Resources::name(ctx.registry, ctx.gbuffer_normal),
        Gl::Resources::name(ctx.registry, ctx.gbuffer_albedo),
        Gl::Resources::name(ctx.registry, ctx.fullscreen.sampled_depth)};
    const std::array<GLenum, 3> formats = {GL_RGBA8, GL_RGBA8, GL_DEPTH_COMPONENT32F};
    InspectorBindings bindings;
    glActiveTexture(GL_TEXTURE0);
    // Validate all three inputs before replacing storage; only shipping G-buffer formats.
    for (std::size_t index = 0; index < sources.size(); ++index) {
        if (!matches_image(sources[index], extent)) {
            return false;
        }
        GLint format = 0;
        glGetTextureLevelParameteriv(sources[index], 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        if (static_cast<GLenum>(format) != formats[index]) {
            return false;
        }
    }
    for (std::size_t index = 0; index < sources.size(); ++index) {
        if (m_snapshot->images[index] == 0) {
            glGenTextures(1, &m_snapshot->images[index]);
            if (m_snapshot->images[index] == 0) {
                return false;
            }
        }
        glBindTexture(GL_TEXTURE_2D, m_snapshot->images[index]);
        Gl::label_gl_object(
            GL_TEXTURE, m_snapshot->images[index], "debug_view_pass.snapshot.image");
        GLint immutable = 0;
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
        if (immutable == GL_FALSE) {
            glTexStorage2D(GL_TEXTURE_2D,
                           1,
                           formats[index],
                           static_cast<GLsizei>(extent.width),
                           static_cast<GLsizei>(extent.height));
        }
        GLint width = 0;
        GLint height = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
        if (width != static_cast<GLint>(extent.width) ||
            height != static_cast<GLint>(extent.height)) {
            return false;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glCopyImageSubData(sources[index],
                           GL_TEXTURE_2D,
                           0,
                           0,
                           0,
                           0,
                           m_snapshot->images[index],
                           GL_TEXTURE_2D,
                           0,
                           0,
                           0,
                           0,
                           static_cast<GLsizei>(extent.width),
                           static_cast<GLsizei>(extent.height),
                           1);
    }
    m_snapshot->images_ready = true;
    controls().image_texture = m_snapshot->snapshot_view.publish(m_snapshot->images[1]);
    return true;
}

// The same three images. The inspector needs single texels of them, so they stay on the CPU, and
// only the albedo goes back to the device for the frozen preview.
bool DebugView::retain_device_images(const RenderContext& ctx) {
    const auto extent = m_snapshot->targets.extent();
    const auto texels = static_cast<std::size_t>(extent.width) * extent.height;
    if (!ctx.registry) {
        return false;
    }
    const auto read = [&](TextureHandle image, PixelFormat format, std::span<std::byte> bytes) {
        const auto* device = PassResources::owner(image);
        return device && device->size(image, 0) == std::pair(extent.width, extent.height) &&
               read_pixels(TextureSlice{*ctx.registry, image},
                           {0, 0, {extent.width, extent.height}},
                           format,
                           bytes);
    };
    auto& kept = *m_snapshot;
    kept.normals.resize(texels * 4);
    kept.albedo.resize(texels * 4);
    kept.depths.resize(texels);
    kept.images_ready = read(ctx.gbuffer_normal,
                             PixelFormat::RGBA8,
                             std::as_writable_bytes(std::span(kept.normals))) &&
                        read(ctx.gbuffer_albedo,
                             PixelFormat::RGBA8,
                             std::as_writable_bytes(std::span(kept.albedo))) &&
                        read(ctx.fullscreen.sampled_depth,
                             PixelFormat::Depth32F,
                             std::as_writable_bytes(std::span(kept.depths))) &&
                        kept.frozen.fill(extent, kept.albedo, "debug_view_pass.snapshot.image");
    if (kept.images_ready) {
        controls().image_texture = kept.snapshot_view.publish(kept.frozen.handle());
    }
    return kept.images_ready;
}

// What the snapshot shader writes for the selected pixel, and its nine by nine neighbors.
bool DebugView::Snapshot::inspect(std::size_t x, std::size_t y, InspectorPixel& pixel) {
    const auto extent = targets.extent();
    const auto at = [&](std::size_t column, std::size_t row) {
        return row * extent.width + column;
    };
    const auto index = at(x, y);
    pixel.id = ids[index];
    for (std::size_t channel = 0; channel < 3; ++channel) {
        pixel.albedo[channel] = static_cast<float>(albedo[index * 4 + channel]) / 255.0f;
    }
    pixel.albedo[3] = normals[index * 4 + 3];
    const auto encoded = glm::vec2(normals[index * 4], normals[index * 4 + 1]) / 255.0f;
    const auto folded = encoded * 2.0f - 1.0f;
    glm::vec3 normal(folded, 1.0f - std::abs(folded.x) - std::abs(folded.y));
    if (normal.z < 0.0f) {
        normal.x = (1.0f - std::abs(folded.y)) * (folded.x >= 0.0f ? 1.0f : -1.0f);
        normal.y = (1.0f - std::abs(folded.x)) * (folded.y >= 0.0f ? 1.0f : -1.0f);
    }
    normal = glm::normalize(normal);
    pixel.normal_depth = {normal.x, normal.y, normal.z, depths[index]};

    std::array<std::array<unsigned char, 4>, 81> around{};
    for (std::size_t texel = 0; texel < around.size(); ++texel) {
        // Four texels to each side, clamped to the image.
        const auto clamped = [](std::size_t center, std::size_t offset, std::size_t size) {
            const auto moved = center + offset;
            return moved < 4 ? std::size_t{0} : std::min(moved - 4, size - 1);
        };
        const auto source =
            at(clamped(x, texel % 9, extent.width), clamped(y, texel / 9, extent.height)) * 4;
        around[texel] = {albedo[source], albedo[source + 1], albedo[source + 2], 255};
    }
    return zoom.fill({9, 9}, around, "debug_view_pass.snapshot.sample_texture");
}

void DebugView::inspect_snapshot(const RenderContext& ctx) {
    auto& control = controls();
    if (m_snapshot) {
        m_snapshot->zoom_view.reset();
    }
    control.zoom_texture = {};
    control.probe_json.clear();
    control.result.clear();
    if (!control.inspector_open || control.x < 0 || control.y < 0 || !m_snapshot ||
        !m_snapshot->ready || !m_snapshot->images_ready) {
        return;
    }
    const auto extent = m_snapshot->targets.extent();
    if (static_cast<std::uint32_t>(control.x) >= extent.width ||
        static_cast<std::uint32_t>(control.y) >= extent.height) {
        control.result = "No selected pixel (coordinates are top-left render texels)";
        return;
    }
    if (without_opengl()) {
        InspectorPixel selected{};
        if (!m_snapshot->inspect(static_cast<std::size_t>(control.x),
                                 extent.height - 1U - static_cast<std::size_t>(control.y),
                                 selected)) {
            control.result = "Inspector storage unavailable";
            return;
        }
        control.zoom_texture = m_snapshot->zoom_view.publish(m_snapshot->zoom.handle());
        describe_pixel(selected);
        return;
    }
    auto& shader = *m_snapshot->shader;
    // A frozen frame skips begin_frame's live admission, so an earlier failure that deleted
    // the sample buffer must be repaired here before any readback.
    if (m_snapshot->sample_buffer == 0 && !prepare_inspector_storage()) {
        return;
    }
    InspectorBindings bindings;
    if (m_snapshot->sample_fbo == 0) {
        glGenFramebuffers(1, &m_snapshot->sample_fbo);
        glGenTextures(1, &m_snapshot->sample_texture);
        if (m_snapshot->sample_fbo == 0 || m_snapshot->sample_texture == 0) {
            m_snapshot->reset_zoom();
            control.result = "Inspector storage unavailable";
            return;
        }
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, m_snapshot->sample_texture);
        Gl::label_gl_object(
            GL_TEXTURE, m_snapshot->sample_texture, "debug_view_pass.snapshot.sample_texture");
        // Zoom is fixed at 9 x 9 nearest texels (324 bytes GPU); only its
        // centre writes the existing 48-byte inspection record. No zoom readback.
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 9, 9);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_snapshot->sample_fbo);
        Gl::label_gl_object(
            GL_FRAMEBUFFER, m_snapshot->sample_fbo, "debug_view_pass.snapshot.sample_fbo");
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D,
                               m_snapshot->sample_texture,
                               0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_snapshot->sample_fbo);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        m_snapshot->reset_zoom();
        control.result = "Inspector target unavailable";
        return;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_snapshot->sample_buffer);
    GLint64 sample_bytes = 0;
    glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &sample_bytes);
    if (sample_bytes != sizeof(InspectorPixel)) {
        m_snapshot->reset_sample();
        control.result = "Inspector storage unavailable";
        return;
    }
    glViewportIndexedf(0, 0, 0, 9, 9);
    for (const auto capability : InspectorBindings::capabilities) {
        glDisable(capability);
    }
    // Only draw-buffer/viewport zero participates; preserve every other indexed enable.
    for (const auto capability : InspectorBindings::indexed_capabilities) {
        glDisablei(capability, 0);
    }
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    shader.use();
    bind_sources(ctx, shader, None);
    shader.setInt("u_inspect", 1);
    shader.setInt("u_zoom", 1);
    shader.setInt("u_pixelX", control.x);
    shader.setInt("u_pixelY", static_cast<int>(extent.height) - 1 - control.y);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_snapshot->sample_buffer);
    glBindVertexArray(m_vao);
    AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLES), 0, 3);
    InspectorPixel pixel{};
    const bool sampled = Gl::read_inspector_pixel(m_snapshot->sample_buffer, pixel);
    shader.setInt("u_inspect", 0);
    shader.setInt("u_zoom", 0);
    if (!sampled) {
        control.result = "Inspector storage unavailable";
        return;
    }
    control.zoom_texture = m_snapshot->zoom_view.publish(m_snapshot->sample_texture);
    describe_pixel(pixel);
}

void DebugView::describe_pixel(const InspectorPixel& pixel) {
    auto& control = controls();
    const auto extent = m_snapshot->targets.extent();
    const auto record = JoinRecord(m_snapshot->table, pixel.id);
    const auto probe = Pass::pixel_json(extent, control.x, control.y, pixel);
    if (probe.empty()) {
        control.result = "Invalid identity / unsupported pixel";
        return;
    }
    control.probe_json = probe;
    control.result =
        nlohmann::json{
            {"frame", m_snapshot->frame},
            {"probe", nlohmann::json::parse(probe)},
            {"record", record},
            {"view", m_snapshot->view},
            {"projection", m_snapshot->projection},
            {"identity_complete", m_snapshot->identity_complete},
            {"identity_supported",
             !record.is_null() &&
                 Pass::producer(record.at("draw").at("shader_variant").get<std::string>(),
                                record.at("draw").at("supported").get<bool>()) !=
                     Pass::ProducerKind::Unsupported}}
            .dump(2);
}

void DebugView::invalidate() {
    Pass::invalidate_selection(controls());
    m_snapshot.reset();
    controls().frame_invalidated = false;
}

DebugView::DebugView() = default;
DebugView::~DebugView() {
    destroy_buffers();
    if (controls().surface_owner == this) {
        controls().surface_owner = nullptr;
    }
}

void DebugView::init_shader(const std::filesystem::path& root_path) {
    m_contribution_shader.reset();
    m_surface.reset();
    const std::string vert = (root_path / "res/shaders/fullscreen_tri.vert").string();
    const std::string frag = (root_path / "res/shaders/debug_view.frag").string();
    m_shader = std::make_unique<Shader>(vert.c_str(), frag.c_str());
    // validate the four G-buffer samplers against the registry.
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("debug_view");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void DebugView::init_buffers() {
    if (without_opengl()) {
        if (!m_triangle) {
            m_triangle = std::make_unique<SceneGeometry>(SceneGeometry::generated(3));
        }
        return;
    }
    if (m_vao != 0) {
        return;
    }
    glCreateVertexArrays(1, &m_vao); // empty; the VS builds the triangle from gl_VertexID
    Gl::label_gl_object(GL_VERTEX_ARRAY, m_vao, "debug_view.vao");
}

void DebugView::destroy_buffers() {
    m_surface.reset();
    if (m_snapshot) {
        Pass::invalidate_selection(controls());
        controls().status = "Diagnostic frame released";
        m_snapshot.reset();
    }
    m_triangle.reset();
    if (m_vao) {
        glDeleteVertexArrays(1, &m_vao);
        m_vao = 0;
    }
}

void DebugView::reset_shader() {
    m_surface.reset();
    m_contribution_shader.reset();
    m_shader.reset();
}

void DebugView::execute(const RenderContext& ctx, int view) {
    // Default-OFF guard: None (0) is a true no-op so the normal render is untouched.
    if (view == None)
        return;
    if (without_opengl()) {
        draw_without_opengl(ctx, view);
        return;
    }
    for (const auto image : {ctx.gbuffer_position,
                             ctx.gbuffer_normal,
                             ctx.gbuffer_albedo,
                             ctx.fullscreen.sampled_depth,
                             ctx.gbuffer_material,
                             ctx.motion_vectors,
                             ctx.authored_surface}) {
        if (image && !Gl::Resources::name(ctx.registry, image))
            return;
    }
    const bool contribution_view =
        (controls().enabled || controls().wireframe) &&
        (Pass::contribution_mode(view) || DiagnosticContributions::surface_mode(view) ||
         Pass::replay_mode(view));
    if (contribution_view && !m_contribution_shader && m_shader) {
        m_contribution_shader =
            std::make_unique<Shader>(m_shader->VertexPath().c_str(),
                                     m_shader->FragmentPath().c_str(),
                                     std::vector<std::string>{},
                                     std::vector<std::string>{"LUMIN_DIAG_VIEWS 1"});
    }
    // Contribution views read live lighting terms and never create an identity snapshot.
    const bool identity_view =
        (controls().enabled || controls().wireframe) && view >= DrawId && !contribution_view;
    Shader* shader = identity_view && m_snapshot && m_snapshot->shader ? m_snapshot->shader.get()
                                                                       : m_shader.get();
    if (contribution_view) {
        // If the opt-in program is unavailable, the original shader's unknown-mode
        // sentinel paints magenta instead of leaving a plausible final scene visible.
        const bool overlay_available = m_contribution_shader && m_contribution_shader->IsValid();
        shader = overlay_available ? m_contribution_shader.get() : m_shader.get();
        // Keep the last requested count visible until another inspection or invalidation.
        // Other contribution views have no single-pixel result.
        if (view != Overdraw || !controls().result.starts_with("Overdraw count ")) {
            controls().result.clear();
        }
        controls().status = overlay_status(view, overlay_available);
    }
    if (!shader || !shader->IsValid() || m_vao == 0)
        return;

    // The live program also declares InspectorResult: keep a valid bounded store
    // bound even though its contribution branches return before inspector access.
    if (contribution_view && !prepare_inspector_storage()) {
        return;
    }
    if (identity_view && (!m_snapshot || m_snapshot->sample_buffer == 0)) {
        return;
    }

    // The overlay also restores everything it touches, independently of replay.
    std::unique_ptr<ReplayStateAccess> overlay_access;
    std::unique_ptr<ReplayStateGuard> overlay_guard;
    if (Pass::replay_mode(view)) {
        overlay_access = Rhi::make_replay_state();
        overlay_guard = std::make_unique<ReplayStateGuard>(*overlay_access);
    }
    std::array<GLint, 2> polygon_mode{};
    std::optional<InspectorStorageBinding> storage_binding;
    if (identity_view || contribution_view) {
        // Both programs declare InspectorResult; binding 7 must hold the validated store.
        storage_binding.emplace();
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_snapshot->sample_buffer);
    }
    // Every fullscreen overlay draws filled triangles, even while a caller left GL_LINE bound.
    const bool force_fill = identity_view || contribution_view || Pass::replay_mode(view);
    if (force_fill) {
        glGetIntegerv(GL_POLYGON_MODE, polygon_mode.data());
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    }
    // Fullscreen overlays read scene visibility from their source; wireframe blends a mask.
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    if (view == Wireframe) {
        // Transparent mask texels preserve the existing shaded image.
        glEnablei(GL_BLEND, 0);
        glBlendFuncSeparatei(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        glBlendEquationSeparatei(0, GL_FUNC_ADD, GL_FUNC_ADD);
    }

    // Near/far come from the frame camera (ctx), used only for Depth-mode linearization.
    // Fall back to the historic defaults if a context arrives without a camera.
    const float near_plane = ctx.camera ? ctx.camera->GetNearPlane() : 0.1f;
    const float far_plane = ctx.camera ? ctx.camera->GetFarPlane() : 4000.0f;

    shader->use();
    shader->setInt("u_farWorldLadder", ctx.far_world_ladder ? 1 : 0);
    shader->setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection);
    shader->setInt("u_mode", view);
    if (identity_view) {
        shader->setInt("u_inspect", 0);
    }
    shader->setFloat("u_near", near_plane);
    shader->setFloat("u_far", far_plane);

    bind_sources(ctx, *shader, view);
    const bool inspect_count = !ctx.frozen_replay && view == Overdraw &&
                               std::exchange(controls().inspect_requested, false);
    const bool count_pixel_valid = inspect_count &&
                                   Pass::contribution_extent(ctx.internal_w(), ctx.internal_h()) &&
                                   controls().x >= 0 && controls().y >= 0 &&
                                   static_cast<unsigned int>(controls().x) < ctx.internal_w() &&
                                   static_cast<unsigned int>(controls().y) < ctx.internal_h();
    if (view == Overdraw) {
        shader->setInt("u_inspect", count_pixel_valid ? 1 : 0);
        shader->setInt("u_pixelX", count_pixel_valid ? controls().x : 0);
        shader->setInt("u_pixelY",
                       count_pixel_valid ? static_cast<int>(ctx.internal_h()) - 1 - controls().y
                                         : 0);
    }
    if (identity_view &&
        (!m_snapshot->ready || m_snapshot->targets.extent().width != ctx.internal_w() ||
         m_snapshot->targets.extent().height != ctx.internal_h())) {
        shader->setInt("u_identityReady", 0);
    }

    if (inspect_count) {
        const InspectorPixel empty{};
        glNamedBufferSubData(m_snapshot->sample_buffer, 0, sizeof(empty), &empty);
    }
    glBindVertexArray(m_vao);
    AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLES), 0, 3);
    if (inspect_count) {
        controls().result = "Overdraw count unavailable (producer, target or selected pixel)";
        if (count_pixel_valid) {
            InspectorPixel pixel{};
            if (Gl::read_inspector_pixel(m_snapshot->sample_buffer, pixel) &&
                pixel.normal_depth[3] == 1.0f) {
                controls().result =
                    pixel.normal_depth[0] >= 16.0f
                        ? "Overdraw count >=16 (saturated); depth test OFF"
                        : "Overdraw count " +
                              std::to_string(static_cast<int>(pixel.normal_depth[0])) +
                              "; depth test OFF";
            }
        }
    }
    glBindVertexArray(0);
    if (force_fill) {
        glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygon_mode[0]));
    }
}

// The views as execute() draws them, without its queries and storage buffer.
void DebugView::draw_without_opengl(const RenderContext& ctx, int view) {
    auto& control = controls();
    const bool overlay = (control.enabled || control.wireframe) && view >= DrawId;
    if (overlay && !m_contribution_shader && m_shader) {
        const std::vector<std::string> defines{"LUMIN_DIAG_VIEWS 1", "LUMIN_DIAG_READ_ONLY 1"};
        m_contribution_shader = std::make_unique<Shader>(m_shader->VertexPath().c_str(),
                                                         m_shader->FragmentPath().c_str(),
                                                         std::vector<std::string>{},
                                                         defines);
    }
    const bool overlay_available =
        overlay && m_contribution_shader && m_contribution_shader->IsValid();
    // The snapshot has its own status, and the inspector its own result.
    const bool identity = view >= DrawId && view <= MeshPath;
    if (overlay && !identity) {
        if (view != Overdraw || !control.result.starts_with("Overdraw count ")) {
            control.result.clear();
        }
        control.status = overlay_status(view, overlay_available);
    }
    const Shader* shader = overlay_available ? m_contribution_shader.get() : m_shader.get();
    if (!shader || !shader->IsValid() || !m_triangle || !ctx.registry) {
        return;
    }
    const bool surface = DiagnosticContributions::surface_mode(view) || Pass::replay_mode(view);
    TextureHandle source;
    if (surface) {
        if (overlay_available && !ctx.frozen_replay && m_surface && m_surface->ready &&
            m_surface->view == view && m_surface->extent.width == ctx.internal_w() &&
            m_surface->extent.height == ctx.internal_h()) {
            source = m_surface->image.handle();
        }
    } else if (identity) {
        if (overlay_available && control.enabled && m_snapshot &&
            m_snapshot->targets.extent().width == ctx.internal_w() &&
            m_snapshot->targets.extent().height == ctx.internal_h()) {
            source = m_snapshot->identity_image(view);
        }
    } else if (control.enabled && Pass::supported_contribution(view) && !ctx.frozen_replay &&
               control.contribution_view == view &&
               control.contribution_size.width == ctx.internal_w() &&
               control.contribution_size.height == ctx.internal_h()) {
        source = control.contribution_image;
    }
    const bool ready = static_cast<bool>(source);
    if (view == Overdraw && !ctx.frozen_replay && std::exchange(control.inspect_requested, false)) {
        control.result = overdraw_count(source, {ctx.internal_w(), ctx.internal_h()});
    }
    const auto raw = [&](TextureHandle image) {
        return view == RawFinite ? image : TextureHandle{};
    };
    const std::array raw_images = {
        raw(ctx.gbuffer_material), raw(ctx.motion_vectors), raw(ctx.authored_surface)};
    const std::array textures = {
        SampledTexture{"gPosition", ctx.gbuffer_position, ViewDimension::Image2D, true},
        SampledTexture{"gNormalMaterial", ctx.gbuffer_normal, ViewDimension::Image2D, true},
        SampledTexture{"gAlbedo", ctx.gbuffer_albedo, ViewDimension::Image2D, true},
        SampledTexture{"gDepth", ctx.fullscreen.sampled_depth, ViewDimension::Image2D, true},
        SampledTexture{"gContribution", source, ViewDimension::Image2D, true},
        SampledTexture{"gRawMaterial", raw_images[0], ViewDimension::Image2D, true},
        SampledTexture{"gRawMotion", raw_images[1], ViewDimension::Image2D, true},
        SampledTexture{"gRawAuthored", raw_images[2], ViewDimension::Image2D, true}};
    const std::array parameters = {
        Parameter{"u_farWorldLadder", ctx.far_world_ladder ? 1 : 0},
        Parameter{"u_gbufferInverseProjection", ctx.gbuffer_inverse_projection},
        // The colors of an identity view are ready to show, as one of the plain terms is.
        Parameter{"u_mode", identity && ready ? static_cast<int>(Ao) : view},
        Parameter{"u_near", ctx.camera ? ctx.camera->GetNearPlane() : 0.1f},
        Parameter{"u_far", ctx.camera ? ctx.camera->GetFarPlane() : 4000.0f},
        Parameter{"u_contributionReady", ready ? 1 : 0},
        Parameter{"u_rawMaterialReady", raw_images[0] ? 1 : 0},
        Parameter{"u_rawMotionReady", raw_images[1] ? 1 : 0},
        Parameter{"u_rawAuthoredReady", raw_images[2] ? 1 : 0}};
    const bool drawn = current_device().graphics().draw_fullscreen(
        {.program = shader->handle(),
         .resources = *ctx.registry,
         .target = ctx.presentation,
         .width = ctx.dest_width(),
         .height = ctx.dest_height(),
         .geometry = m_triangle->handle(),
         // Transparent mask texels preserve the existing shaded image.
         .state = Presentation{.window = !ctx.offscreen_active, .over = view == Wireframe},
         .binding_exit = BindingExit::Unbind,
         .textures = std::span(textures).first(overlay_available ? textures.size() : 4),
         .parameters = std::span(parameters).first(overlay_available ? parameters.size() : 5)});
    if (!drawn) {
        control.status = "Debug view refused by the renderer";
    }
}

void DebugView::bind_sources(const RenderContext& ctx, Shader& shader, int view) {
    const bool snapshot = m_snapshot && &shader == m_snapshot->shader.get();
    const bool retained = snapshot && m_snapshot->images_ready;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D,
                  retained ? 0 : Gl::Resources::name(ctx.registry, ctx.gbuffer_position));
    shader.setInt("gPosition", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D,
                  retained ? m_snapshot->images[0]
                           : Gl::Resources::name(ctx.registry, ctx.gbuffer_normal));
    shader.setInt("gNormalMaterial", 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D,
                  retained ? m_snapshot->images[1]
                           : Gl::Resources::name(ctx.registry, ctx.gbuffer_albedo));
    shader.setInt("gAlbedo", 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D,
                  retained ? m_snapshot->images[2]
                           : Gl::Resources::name(ctx.registry, ctx.fullscreen.sampled_depth));
    shader.setInt("gDepth", 3);

    // The frozen inspection program must read its own retained attachments and identity
    // table whatever overlay is displayed, so this branch precedes every mode branch.
    if (snapshot) {
        const bool ready = controls().enabled && m_snapshot->ready;
        shader.setInt("u_identityReady", ready ? 1 : 0);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, ready ? m_snapshot->targets.texture() : 0);
        shader.setInt("gIdentity", 4);
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_BUFFER, ready ? m_snapshot->metadata_texture : 0);
        shader.setInt("gDrawMetadata", 5);
        return;
    }

    if (DiagnosticContributions::surface_mode(view) || Pass::replay_mode(view)) {
        const bool ready = (controls().enabled || controls().wireframe) && !ctx.frozen_replay &&
                           m_surface && m_surface->ready && m_surface->view == view &&
                           m_surface->extent.width == ctx.internal_w() &&
                           m_surface->extent.height == ctx.internal_h();
        shader.setInt("u_contributionReady", ready ? 1 : 0);
        if (view == RawFinite) {
            shader.setInt("u_rawMaterialReady",
                          Gl::Resources::name(ctx.registry, ctx.gbuffer_material) != 0 ? 1 : 0);
            shader.setInt("u_rawMotionReady",
                          Gl::Resources::name(ctx.registry, ctx.motion_vectors) != 0 ? 1 : 0);
            shader.setInt("u_rawAuthoredReady",
                          Gl::Resources::name(ctx.registry, ctx.authored_surface) != 0 ? 1 : 0);
            glActiveTexture(GL_TEXTURE7);
            glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(ctx.registry, ctx.gbuffer_material));
            glActiveTexture(GL_TEXTURE8);
            glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(ctx.registry, ctx.motion_vectors));
            glActiveTexture(GL_TEXTURE9);
            glBindTexture(GL_TEXTURE_2D, Gl::Resources::name(ctx.registry, ctx.authored_surface));
        }
        glActiveTexture(GL_TEXTURE6);
        glBindTexture(GL_TEXTURE_2D, ready ? m_surface->texture : 0);
        return;
    }
    if (Pass::contribution_mode(view)) {
        const auto& control = controls();
        const bool ready = control.enabled && Pass::supported_contribution(view) &&
                           !ctx.frozen_replay && control.contribution_view == view &&
                           control.contribution_size.width == ctx.internal_w() &&
                           control.contribution_size.height == ctx.internal_h() &&
                           matches_image(control.contribution_texture, control.contribution_size);
        shader.setInt("u_contributionReady", ready ? 1 : 0);
        glActiveTexture(GL_TEXTURE6);
        glBindTexture(GL_TEXTURE_2D, ready ? control.contribution_texture : 0);
        return;
    }
}

} // namespace Luminumbra::Rendering::Rhi
