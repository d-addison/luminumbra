#include "../DiagnosticTargets.h"
#include "../../DiagnosticContributions.h"
#include "../../DiagnosticDrawTable.h"
#include "../../DiagnosticReadback.h"
#include "../../GBufferTargets.h"
#include "../../Shader.h"
#include "../PassResources.h"
#include "../ReadPixels.h"
#include "LegacyResources.h"
#include "ReadPixels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Rendering {
struct GBufferDiagnosticCapture::State {
    explicit State(DiagnosticDrawTable& draw_table);
    ~State();
    DiagnosticTargets* targets = nullptr;
    DiagnosticDrawTable& table;
    // The target owner outlives this scope. Detach before resetting the lease.
    DiagnosticTargets::AttachmentLease attachment_lease;
    DiagnosticTargets* forward_targets = nullptr;
    // Optional caller-owned, frame-bound evidence; outlives the scope.
    DiagnosticForwardPresence* forward_presence = nullptr;
    // The attached OpenGL name. Any other backend stores 1 here and its handle below.
    std::uint32_t framebuffer = 0;
    Rhi::TargetHandle target{};
    Rhi::ProgramHandle program{};
    // GL guarantees at least eight draw buffers; refuse contexts above this
    // bounded snapshot capacity rather than partially restoring their state.
    std::array<std::uint32_t, 32> buffers{};
    std::array<std::uint8_t, 4> color_mask{};
    int buffer_count = 0;
    bool failed = false;
    bool snapshot_failed = false;
    bool captured = false;
    bool refused = false;
    bool forward = false;
    bool forward_captured = false;
    struct Variant {
        std::string vertex;
        std::string fragment;
        bool ladder;
        bool zero_ids;
        std::vector<std::string> feedback_varyings;
        std::unique_ptr<Shader> shader;
        int identity;
    };
    // Deferred and contributor variants share the kMaxVariants program budget.
    std::vector<Variant> variants;
    std::string_view failure;
};

GBufferDiagnosticCapture::State::State(DiagnosticDrawTable& draw_table)
    : table(draw_table) {}

GBufferDiagnosticCapture::State::~State() = default;

GBufferDiagnosticCapture::GBufferDiagnosticCapture(DiagnosticDrawTable& table) {
    if (Current()) {
        throw std::logic_error("Diagnostic capture scopes cannot nest");
    }
    if (table.resolve(1)) {
        throw std::invalid_argument("Diagnostic capture requires a fresh draw table");
    }
    state_ = std::make_unique<State>(table);
    SetCurrent(this);
}

GBufferDiagnosticCapture::GBufferDiagnosticCapture(DiagnosticTargets& targets,
                                                   DiagnosticDrawTable& table,
                                                   DiagnosticTargets* forward_targets,
                                                   DiagnosticForwardPresence* forward_presence) {
    if (forward_targets == &targets) {
        throw std::invalid_argument("Forward identities require distinct storage");
    }
    if (Current()) {
        throw std::logic_error("Diagnostic capture scopes cannot nest");
    }
    if (table.resolve(1)) {
        throw std::invalid_argument("Diagnostic capture requires a fresh draw table");
    }
    if (forward_presence && !forward_presence->fresh()) {
        throw std::invalid_argument("Forward evidence requires a fresh collector");
    }
    state_ = std::make_unique<State>(table);
    state_->targets = &targets;
    state_->forward_targets = forward_targets;
    state_->forward_presence = forward_presence;
    if (forward_presence && !forward_targets) {
        abort();
    }
    SetCurrent(this);
}

GBufferDiagnosticCapture::~GBufferDiagnosticCapture() {
    try {
        detach();
    } catch (...) {
        abort();
    }
    SetCurrent(nullptr);
}

bool GBufferDiagnosticCapture::attachment_failed() const noexcept {
    return state_->failed;
}

void GBufferDiagnosticCapture::abort() noexcept {
    state_->failed = true;
    state_->snapshot_failed = true;
    forward_presence_unavailable();
}

void GBufferDiagnosticCapture::forward_presence_unavailable() noexcept {
    if (state_->forward_presence) {
        state_->forward_presence->unavailable();
    }
}

void GBufferDiagnosticCapture::unsupported(std::string_view producer,
                                           std::uint32_t lod,
                                           DiagnosticOwnership ownership,
                                           DiagnosticPass pass) {
    state_->failed = true;
    // Any unsupported record makes the frame's forward evidence unavailable.
    forward_presence_unavailable();
    if (state_->refused) {
        return;
    }
    DiagnosticId unused{};
    if (!state_->table.submit({.mesh_path = {},
                               .shader_variant = producer,
                               .chunk = {},
                               .lod = lod,
                               .ownership = ownership,
                               .pass = pass,
                               .provenance = DiagnosticProvenance::Unsupported},
                              unused)) {
        state_->refused = true;
    }
}

bool GBufferDiagnosticCapture::refused() const {
    return state_->refused;
}

bool GBufferDiagnosticCapture::complete() const {
    return state_->captured && !state_->framebuffer && !state_->attachment_lease &&
           !state_->failed && !state_->refused && state_->table.complete_coverage();
}

bool GBufferDiagnosticCapture::snapshot_ready() const {
    return state_->captured && !state_->framebuffer && !state_->attachment_lease &&
           !state_->snapshot_failed && !state_->refused;
}

Shader* GBufferDiagnosticCapture::variant(Shader* shader,
                                          bool ladder,
                                          const std::vector<std::string>& feedback_varyings,
                                          bool zero_ids) {
    if (!state_->framebuffer) {
        return shader;
    }
    if (!shader || !shader->IsValid()) {
        abort();
        unsupported("diagnostic_base_shader_unavailable",
                    0,
                    DiagnosticOwnership::Live,
                    state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
        return shader;
    }
    // At most kMaxVariants programs and three 64-byte feedback names per program.
    if (feedback_varyings.size() > 3 ||
        std::any_of(feedback_varyings.begin(), feedback_varyings.end(), [](const auto& name) {
            return name.size() > 64;
        })) {
        abort();
        unsupported("diagnostic_shader_variant_limit",
                    0,
                    DiagnosticOwnership::Live,
                    state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
        return shader;
    }
    for (const auto& entry : state_->variants) {
        if (entry.vertex == shader->VertexPath() && entry.fragment == shader->FragmentPath() &&
            entry.ladder == ladder && entry.zero_ids == zero_ids &&
            entry.feedback_varyings == feedback_varyings) {
            return entry.shader.get();
        }
    }
    if (state_->variants.size() >= kMaxVariants) {
        abort();
        unsupported("diagnostic_shader_variant_limit",
                    0,
                    DiagnosticOwnership::Live,
                    state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
        return shader;
    }
    std::vector<std::string> defines{zero_ids ? "LUMIN_DIAG_ZERO_IDS 1" : "LUMIN_DIAG_IDS 1"};
    if (ladder) {
        defines.emplace_back("LUMINUMBRA_FAR_WORLD_LADDER 1");
    }
    auto diagnostic = std::make_unique<Shader>(
        shader->VertexPath().c_str(), shader->FragmentPath().c_str(), feedback_varyings, defines);
    const bool device = static_cast<bool>(state_->target);
    const auto name = device ? 0u : Rhi::Gl::program_name(diagnostic->handle());
    const bool program = device ? diagnostic->IsValid() : name != 0;
    // Only OpenGL writes the identity by its location.
    const GLint identity = device ? 0 : name ? glGetUniformLocation(name, "u_diagnosticIds") : -1;
    if (!program || (!zero_ids && identity < 0)) {
        abort();
        unsupported("diagnostic_shader_variant_unavailable",
                    0,
                    DiagnosticOwnership::Live,
                    state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
        return shader;
    }
    state_->variants.push_back({shader->VertexPath(),
                                shader->FragmentPath(),
                                ladder,
                                zero_ids,
                                feedback_varyings,
                                std::move(diagnostic),
                                identity});
    return state_->variants.back().shader.get();
}

void GBufferDiagnosticCapture::write(const Shader& shader, const DiagnosticSubmission& submission) {
    if (!state_->framebuffer) {
        return;
    }
    const bool matching_pass =
        submission.pass == (state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
    if (!matching_pass) {
        unsupported("diagnostic_contributor_pass_mismatch",
                    submission.lod,
                    submission.ownership,
                    submission.pass);
    }
    for (const auto& entry : state_->variants) {
        if (entry.shader.get() != &shader) {
            continue;
        }
        if (entry.zero_ids) {
            // A zero-output program cannot certify a supported identity.
            abort();
            return;
        }
        DiagnosticId id{};
        if (submission.provenance == DiagnosticProvenance::Unsupported) {
            state_->failed = true;
            forward_presence_unavailable();
        }
        if (matching_pass && !state_->refused && !state_->table.submit(submission, id)) {
            state_->refused = true;
            state_->failed = true;
            forward_presence_unavailable();
        }
        if (matching_pass && !state_->refused && state_->forward_presence && state_->forward) {
            state_->forward_presence->submit(submission, id);
        }
        // Refused draws carry no identity, never the previous draw's ID. Once
        // refused, do no more registry work or allocation for this capture.
        if (state_->target) {
            Rhi::set_uniform(
                shader.handle(), "u_diagnosticIds", glm::uvec4(id[0], id[1], id[2], id[3]));
            return;
        }
        const auto program = Rhi::Gl::program_name(shader.handle());
        glProgramUniform4uiv(program, entry.identity, 1, id.data());
        return;
    }
    unsupported(
        "diagnostic_writer_without_variant", submission.lod, submission.ownership, submission.pass);
    abort();
}

void GBufferDiagnosticCapture::write_current(const DiagnosticSubmission& submission) {
    const auto record_contributor = [&] {
        abort(); // A table entry alone cannot describe the blended pixel.
        if (state_->refused) {
            return;
        }
        constexpr std::string_view suffix = ":contributor_only";
        // Bound the temporary label before copying, including its coverage suffix.
        if (submission.shader_variant.empty() ||
            submission.shader_variant.size() > 1024 - suffix.size()) {
            unsupported("diagnostic_contributor_label_limit",
                        submission.lod,
                        submission.ownership,
                        submission.pass);
            return;
        }
        const std::string label = std::string(submission.shader_variant) + std::string(suffix);
        auto contributor = submission;
        contributor.shader_variant = label;
        DiagnosticId id{};
        if (!state_->table.submit(contributor, id)) {
            unsupported("diagnostic_contributor_identity_refused",
                        submission.lod,
                        submission.ownership,
                        submission.pass);
            state_->refused = true;
        }
    };
    if (!state_->framebuffer) {
        if (submission.pass == DiagnosticPass::Forward) {
            record_contributor();
        }
        return;
    }
    GLint program = 0;
    if (!state_->target) {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    }
    for (const auto& entry : state_->variants) {
        if (state_->target
                ? entry.shader->handle() == state_->program
                : Rhi::Gl::program_name(entry.shader->handle()) == static_cast<GLuint>(program)) {
            write(*entry.shader, submission);
            return;
        }
    }
    if (submission.pass == DiagnosticPass::Forward) {
        record_contributor();
        return;
    }
    unsupported(
        "diagnostic_writer_without_variant", submission.lod, submission.ownership, submission.pass);
    abort();
}

void GBufferDiagnosticCapture::clear_current_identity() {
    if (!state_->framebuffer) {
        return;
    }
    if (state_->target) {
        if (writes_ids(state_->program)) {
            Rhi::set_uniform(state_->program, "u_diagnosticIds", glm::uvec4(0u));
        }
        return;
    }
    GLint program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    for (const auto& entry : state_->variants) {
        const auto name = Rhi::Gl::program_name(entry.shader->handle());
        if (name == static_cast<GLuint>(program)) {
            const DiagnosticId id{};
            glProgramUniform4uiv(name, entry.identity, 1, id.data());
            return;
        }
    }
}

bool GBufferDiagnosticCapture::deferred_attached() const {
    return state_->framebuffer != 0 && !state_->forward;
}

Rhi::TargetHandle GBufferDiagnosticCapture::attached_target() const {
    return state_->target;
}

Rhi::TextureHandle GBufferDiagnosticCapture::plane() const {
    return state_->attachment_lease.image();
}

bool GBufferDiagnosticCapture::writes_ids(Rhi::ProgramHandle program) const {
    return std::ranges::any_of(
        state_->variants, [&](const auto& entry) { return entry.shader->handle() == program; });
}

void GBufferDiagnosticCapture::use(Rhi::ProgramHandle program) noexcept {
    state_->program = program;
}

// What a caller that asked for an attachment gets. A failure ends the capture.
bool GBufferDiagnosticCapture::attached(bool ok) {
    if (!ok) {
        abort();
        const auto reason = std::exchange(state_->failure, {});
        unsupported(reason, 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
    }
    return ok;
}

bool GBufferDiagnosticCapture::attach_forward(std::uint32_t framebuffer,
                                              std::uint32_t color_texture,
                                              const DiagnosticExtent& extent) {
    if (!state_->forward_targets) {
        // Original forward submissions still register exact contributor-only records.
        // Without pixel storage the frame remains ineligible for publication.
        abort();
        return false;
    }
    return attached(attach_target(framebuffer, color_texture, false, extent, true));
}

bool GBufferDiagnosticCapture::attach_forward(Rhi::TargetHandle target,
                                              const DiagnosticExtent& extent) {
    if (!state_->forward_targets) {
        abort();
        return false;
    }
    auto* device = Rhi::PassResources::owner(target);
    if (!device) {
        state_->failure = "missing_gbuffer";
        return attached(false);
    }
    return attached(attach_device(*device, target, {}, extent, true));
}

bool GBufferDiagnosticCapture::attach(const GBuffer& gbuffer, const DiagnosticExtent& extent) {
    auto* device = Rhi::PassResources::owner(gbuffer.target);
    if (!(device ? attach_device(*device, gbuffer.target, gbuffer.position(), extent, false)
                 : attach_target(Rhi::Gl::Resources::name(gbuffer.owner, gbuffer.target),
                                 Rhi::Gl::Resources::name(gbuffer.owner, gbuffer.position()),
                                 static_cast<bool>(gbuffer.authored()),
                                 extent,
                                 false))) {
        abort();
        const auto reason = std::exchange(state_->failure, {});
        unsupported(reason);
        return false;
    }
    return true;
}

void GBufferDiagnosticCapture::detach() {
    detach_target();
    if (!state_->failure.empty()) {
        abort();
        const auto reason = std::exchange(state_->failure, {});
        unsupported(reason,
                    0,
                    DiagnosticOwnership::Live,
                    state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer);
    }
}

// The checks and the reasons are those of attach_target(). The draws themselves add the
// output, so nothing is bound here.
bool GBufferDiagnosticCapture::attach_device(Rhi::PassResources& device,
                                             Rhi::TargetHandle target,
                                             Rhi::TextureHandle position,
                                             const DiagnosticExtent& extent,
                                             bool forward) {
    const auto refuse = [&](std::string_view reason) {
        state_->failure = reason;
        return false;
    };
    if (state_->framebuffer != 0 || (forward ? !state_->captured : state_->forward_captured)) {
        return refuse("nested_gbuffer_attachment");
    }
    if (!state_->targets) {
        return refuse("diagnostic_target_storage_unavailable");
    }
    if (!forward) {
        if (!position) {
            return refuse("missing_gbuffer");
        }
        const auto size = device.size(position, 0);
        if (size.first != extent.width || size.second != extent.height) {
            return refuse("diagnostic_gbuffer_extent_mismatch");
        }
    }
    auto& targets = forward ? *state_->forward_targets : *state_->targets;
    const bool already_captured = forward ? state_->forward_captured : state_->captured;
    if (already_captured &&
        (targets.extent().width != extent.width || targets.extent().height != extent.height)) {
        return refuse("diagnostic_continuation_extent_mismatch");
    }
    if (!targets.ensure(true, extent, 7) || !targets.image()) {
        return refuse("diagnostic_integer_target_unsupported");
    }
    if (!already_captured && !device.clear(targets.image(), 0.0f)) {
        return refuse("diagnostic_integer_target_unsupported");
    }
    state_->attachment_lease = targets.acquire_attachment_lease();
    if (!state_->attachment_lease) {
        return refuse("diagnostic_attachment_lease_unavailable");
    }
    state_->framebuffer = 1;
    state_->target = target;
    state_->forward = forward;
    (forward ? state_->forward_captured : state_->captured) = true;
    return true;
}

bool GBufferDiagnosticCapture::attach_target(std::uint32_t framebuffer,
                                             std::uint32_t position,
                                             bool authored,
                                             const DiagnosticExtent& extent,
                                             bool forward) {
    if (state_->framebuffer != 0 || (forward ? !state_->captured : state_->forward_captured)) {
        state_->failure = "nested_gbuffer_attachment";
        return false;
    }
    if (!state_->targets) {
        state_->failure = "diagnostic_target_storage_unavailable";
        return false;
    }
    if (!framebuffer || !position || !glIsFramebuffer(framebuffer) || !glIsTexture(position)) {
        state_->failure = "missing_gbuffer";
        return false;
    }
    GLint max_buffers = 0;
    GLint max_attachments = 0;
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &max_buffers);
    glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &max_attachments);
    if (max_buffers < 7 || max_buffers > static_cast<GLint>(state_->buffers.size()) ||
        max_attachments < 7) {
        state_->failure = "diagnostic_mrt_capability";
        return false;
    }
    GLint saved_texture = 0;
    GLint width = 0;
    GLint height = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_texture);
    glBindTexture(GL_TEXTURE_2D, position);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(saved_texture));
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) != extent.width ||
        static_cast<std::uint32_t>(height) != extent.height) {
        state_->failure = "diagnostic_gbuffer_extent_mismatch";
        return false;
    }
    GLint saved_framebuffer = 0;
    GLint attachment_type = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &saved_framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                          GL_COLOR_ATTACHMENT6,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                          &attachment_type);
    if (attachment_type != GL_NONE) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(saved_framebuffer));
        state_->failure = "diagnostic_attachment_occupied";
        return false;
    }
    state_->buffer_count = max_buffers;
    for (GLsizei index = 0; index < max_buffers; ++index) {
        GLint buffer = 0;
        glGetIntegerv(GL_DRAW_BUFFER0 + static_cast<GLenum>(index), &buffer);
        state_->buffers[static_cast<std::size_t>(index)] = static_cast<GLenum>(buffer);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(saved_framebuffer));
    auto& targets = forward ? *state_->forward_targets : *state_->targets;
    const bool already_captured = forward ? state_->forward_captured : state_->captured;
    // Continuations keep earlier IDs, so resizing either plane mid-frame must refuse.
    if (already_captured &&
        (targets.extent().width != extent.width || targets.extent().height != extent.height)) {
        state_->failure = "diagnostic_continuation_extent_mismatch";
        return false;
    }
    if (!forward) {
        GLint attached = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            framebuffer, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attached);
        if (static_cast<GLuint>(attached) != position) {
            state_->failure = "missing_gbuffer";
            return false;
        }
    }
    if (!targets.ensure(true, extent, 7)) {
        state_->failure = "diagnostic_integer_target_unsupported";
        return false;
    }
    state_->attachment_lease = targets.acquire_attachment_lease();
    if (!state_->attachment_lease) {
        state_->failure = "diagnostic_attachment_lease_unavailable";
        return false;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glGetBooleani_v(GL_COLOR_WRITEMASK, 6, state_->color_mask.data());
    glColorMaski(6, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                           GL_COLOR_ATTACHMENT6,
                           GL_TEXTURE_2D,
                           state_->attachment_lease.texture(),
                           0);
    const std::array<GLenum, 7> buffers{GL_COLOR_ATTACHMENT0,
                                        GL_COLOR_ATTACHMENT1,
                                        GL_COLOR_ATTACHMENT2,
                                        GL_COLOR_ATTACHMENT3,
                                        GL_COLOR_ATTACHMENT4,
                                        authored ? GLenum{GL_COLOR_ATTACHMENT5} : GLenum{GL_NONE},
                                        GL_COLOR_ATTACHMENT6};
    if (forward || already_captured) {
        auto forward_buffers = state_->buffers;
        forward_buffers[6] = GL_COLOR_ATTACHMENT6;
        glDrawBuffers(state_->buffer_count, forward_buffers.data());
    } else {
        glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    }
    const bool complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    state_->framebuffer = framebuffer;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(saved_framebuffer));
    if (!complete) {
        detach_target();
        state_->failure = "diagnostic_mrt_incomplete";
        return false;
    }
    if (!already_captured) {
        glClearTexImage(
            state_->attachment_lease.texture(), 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, nullptr);
    }
    state_->forward = forward;
    if (forward) {
        state_->forward_captured = true;
    } else {
        state_->captured = true;
    }
    return true;
}

void GBufferDiagnosticCapture::detach_device() {
    const bool retired = !Rhi::PassResources::owner(state_->target);
    state_->framebuffer = 0;
    state_->target = {};
    if (retired) {
        state_->failed = true;
        state_->failure = "gbuffer_retired_during_capture";
        state_->snapshot_failed = true;
        forward_presence_unavailable();
    }
    state_->attachment_lease.reset();
}

void GBufferDiagnosticCapture::detach_target() {
    if (!state_->framebuffer) {
        return;
    }
    sample_forward_presence();
    if (state_->target) {
        detach_device();
        return;
    }
    GLint saved_framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &saved_framebuffer);
    // Any registry path (destroy_owned, destroy_all_owned, replace_targets) can
    // retire the attached framebuffer, and GL may reuse its name. Restore the
    // draw-buffer state only on the object that still holds the leased attachment.
    bool attached = glIsFramebuffer(state_->framebuffer) == GL_TRUE;
    if (attached) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state_->framebuffer);
        GLint object_type = GL_NONE;
        GLint object_name = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                              &object_type);
        if (object_type == GL_TEXTURE) {
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                  GL_COLOR_ATTACHMENT6,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                  &object_name);
        }
        attached = object_type == GL_TEXTURE &&
                   static_cast<GLuint>(object_name) == state_->attachment_lease.texture();
        if (attached) {
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
            glDrawBuffers(state_->buffer_count, state_->buffers.data());
        }
    }
    // The color mask is context state, so it is restored even after retirement.
    glColorMaski(6,
                 state_->color_mask[0],
                 state_->color_mask[1],
                 state_->color_mask[2],
                 state_->color_mask[3]);
    state_->framebuffer = 0;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(saved_framebuffer));
    if (!attached) {
        // The pass drew into a retired or foreign framebuffer: never publish it.
        state_->failed = true;
        state_->failure = "gbuffer_retired_during_capture";
        state_->snapshot_failed = true;
        forward_presence_unavailable();
    }
    // Keep storage protected until detachment and caller-state restoration finish.
    state_->attachment_lease.reset();
}

void GBufferDiagnosticCapture::sample_forward_presence() noexcept {
    if (!state_->forward || !state_->forward_presence) {
        return;
    }
    const bool device = static_cast<bool>(state_->target);
    if (state_->failed || !state_->forward_presence->can_sample() || !state_->forward_targets ||
        (!device && (!glGetTextureSubImage || glGetError() != GL_NO_ERROR))) {
        abort();
        return;
    }
    try {
        const auto extent = state_->forward_targets->extent();
        // At most 16M RGBA32UI pixels / 256 MiB staging, checked before allocation.
        if (extent.width == 0 || extent.height == 0 || extent.width > 16384 ||
            extent.height > 16384 || extent.width > 16777216 / extent.height) {
            abort();
            return;
        }
        std::vector<DiagnosticId> plane(static_cast<std::size_t>(extent.width) * extent.height);
        if (device) {
            const auto image = state_->forward_targets->image();
            auto* owner = Rhi::PassResources::owner(image);
            if (!owner || !owner->read(image, 0, std::as_writable_bytes(std::span(plane))) ||
                !state_->forward_presence->join_stage(state_->table, plane, extent)) {
                abort();
            }
            return;
        }
        const Rhi::Gl::ScopedPack restore;
        glGetTextureSubImage(state_->forward_targets->texture(),
                             0,
                             0,
                             0,
                             0,
                             static_cast<GLsizei>(extent.width),
                             static_cast<GLsizei>(extent.height),
                             1,
                             GL_RGBA_INTEGER,
                             GL_UNSIGNED_INT,
                             static_cast<GLsizei>(plane.size() * sizeof(DiagnosticId)),
                             plane.data());
        if (glGetError() != GL_NO_ERROR ||
            !state_->forward_presence->join_stage(state_->table, plane, extent)) {
            abort();
        }
    } catch (...) {
        abort(); // Allocation/readback refusal still restores the original attachment.
    }
}

void GBufferDiagnosticCapture::before_destroy(const GBuffer& gbuffer) {
    if (state_->framebuffer &&
        (state_->target
             ? state_->target == gbuffer.target
             : state_->framebuffer == Rhi::Gl::Resources::name(gbuffer.owner, gbuffer.target))) {
        detach_target();
        state_->failed = true;
        state_->snapshot_failed = true;
        forward_presence_unavailable();
        if (state_->failure.empty()) {
            state_->failure = "gbuffer_recreated_during_capture";
        }
    }
}

namespace Rhi {

namespace {
// Row by row, as in read_aov().
void decode_normals(std::span<const unsigned char> row, bool material, std::span<float> samples) {
    for (std::size_t x = 0; x < row.size() / 4; ++x) {
        const auto offset = x * 4U;
        if (material) {
            samples[x] = row[offset + 3];
            continue;
        }
        float nx = static_cast<float>(row[offset]) / 255.0f * 2.0f - 1.0f;
        float ny = static_cast<float>(row[offset + 1]) / 255.0f * 2.0f - 1.0f;
        const float nz = 1.0f - std::abs(nx) - std::abs(ny);
        if (nz < 0.0f) {
            const float old_x = nx;
            nx = (1.0f - std::abs(ny)) * (nx >= 0.0f ? 1.0f : -1.0f);
            ny = (1.0f - std::abs(old_x)) * (ny >= 0.0f ? 1.0f : -1.0f);
        }
        const float length = std::sqrt(nx * nx + ny * ny + nz * nz);
        samples[x * 3] = nx / length;
        samples[x * 3 + 1] = ny / length;
        samples[x * 3 + 2] = nz / length;
    }
}
} // namespace

bool diagnostic_readback_supported(const DiagnosticExtent& extent) {
    // Vulkan devices of Diligent draw to eight images and to 32-bit integers.
    if (without_opengl())
        return extent.width <= 16384 && extent.height <= 16384;
    if (glGetInternalformativ == nullptr || glTexStorage2D == nullptr ||
        glClearTexImage == nullptr || glReadPixels == nullptr) {
        return false;
    }
    GLint buffers = 0, attachments = 0, size = 0, renderable = 0;
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &buffers);
    glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &attachments);
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &size);
    glGetInternalformativ(GL_TEXTURE_2D, GL_RGBA32UI, GL_FRAMEBUFFER_RENDERABLE, 1, &renderable);
    return buffers >= 7 && buffers <= 32 && attachments >= 7 &&
           size >= static_cast<GLint>(extent.width) && size >= static_cast<GLint>(extent.height) &&
           (renderable == GL_FULL_SUPPORT || renderable == GL_CAVEAT_SUPPORT);
}

bool DiagnosticSource::shape(std::size_t count, std::size_t channels) const {
    std::size_t retained = 0;
    return DiagnosticReadbackBudget(extent_, retained) && gbuffer_.owner &&
           count == static_cast<std::size_t>(extent_.width) * extent_.height * channels &&
           gbuffer_.owner->valid(gbuffer_.target);
}

bool DiagnosticSource::read_aov(DiagnosticAov aov, std::span<float> samples) {
    if (aov != DiagnosticAov::Albedo && aov != DiagnosticAov::Normal &&
        aov != DiagnosticAov::Depth && aov != DiagnosticAov::Material) {
        return false;
    }
    const bool rgb = aov == DiagnosticAov::Albedo || aov == DiagnosticAov::Normal;
    if (!shape(samples.size(), rgb ? 3U : 1U)) {
        return false;
    }
    const bool depth = aov == DiagnosticAov::Depth;
    const bool albedo = aov == DiagnosticAov::Albedo;
    const GLenum color =
        albedo || depth ? GLenum{GL_COLOR_ATTACHMENT2} : GLenum{GL_COLOR_ATTACHMENT1};
    const GLenum point = depth ? GLenum{GL_DEPTH_ATTACHMENT} : color;
    const auto image = gbuffer_.images[depth ? 5u : (albedo ? 2u : 1u)];
    if (without_opengl()) {
        const TextureSlice source{*gbuffer_.owner, image};
        const Extent whole{extent_.width, extent_.height};
        if (albedo || depth)
            return read_pixels(source,
                               {0, 0, whole},
                               depth ? PixelFormat::Depth32F : PixelFormat::RGB32F,
                               std::as_writable_bytes(samples));
        std::vector<unsigned char> stored(static_cast<std::size_t>(whole.width) * whole.height * 4);
        if (!read_pixels(source, {0, 0, whole}, PixelFormat::RGBA8, std::span(stored)))
            return false;
        decode_normals(stored, aov == DiagnosticAov::Material, samples);
        return true;
    }
    const auto target = Gl::Resources::name(*gbuffer_.owner, gbuffer_.target);
    if (!Gl::matches_attachment(
            target, point, Gl::Resources::name(*gbuffer_.owner, image), extent_)) {
        return false;
    }
    const Gl::ScopedReadBuffer read(target, color);
    const Gl::ScopedPack pack;
    if (albedo || depth) {
        glReadPixels(0,
                     0,
                     static_cast<GLsizei>(extent_.width),
                     static_cast<GLsizei>(extent_.height),
                     rgb ? GL_RGB : GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     samples.data());
        return glGetError() == GL_NO_ERROR;
    }
    std::array<unsigned char, 16384U * 4U> row{};
    for (std::uint32_t y = 0; y < extent_.height; ++y) {
        glReadPixels(0,
                     static_cast<GLint>(y),
                     static_cast<GLsizei>(extent_.width),
                     1,
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     row.data());
        if (glGetError() != GL_NO_ERROR) {
            return false;
        }
        const auto start = static_cast<std::size_t>(y) * extent_.width;
        decode_normals(std::span(row).first(static_cast<std::size_t>(extent_.width) * 4U),
                       aov == DiagnosticAov::Material,
                       samples.subspan(start * (rgb ? 3U : 1U)));
    }
    return true;
}

bool DiagnosticSource::read_ids(std::span<DiagnosticId> pixels) {
    if (!shape(pixels.size(), 1) || (targets_.texture() == 0 && !targets_.image()) ||
        targets_.extent().width != extent_.width || targets_.extent().height != extent_.height) {
        return false;
    }
    if (targets_.image()) {
        auto* device = PassResources::owner(targets_.image());
        return device && device->read(targets_.image(), 0, std::as_writable_bytes(pixels));
    }
    if (!Gl::matches_attachment(
            targets_.framebuffer(), GL_COLOR_ATTACHMENT0, targets_.texture(), extent_)) {
        return false;
    }
    const Gl::ScopedReadBuffer read(targets_.framebuffer(), GL_COLOR_ATTACHMENT0);
    const Gl::ScopedPack pack;
    glReadPixels(0,
                 0,
                 static_cast<GLsizei>(extent_.width),
                 static_cast<GLsizei>(extent_.height),
                 GL_RGBA_INTEGER,
                 GL_UNSIGNED_INT,
                 pixels.data());
    return glGetError() == GL_NO_ERROR;
}

} // namespace Rhi
} // namespace Luminumbra::Rendering
