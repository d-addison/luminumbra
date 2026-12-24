#pragma once
#include "DiagnosticCapture.h"
#include "DiagnosticTargets.h"
#include "GBuffer.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
namespace Luminumbra::Rendering::Rhi {
class PassResources;
}
namespace Luminumbra::Rendering {
class RenderResourceRegistry;
class DiagnosticDrawTable;
class DiagnosticForwardPresence;
struct DiagnosticSubmission;
class Shader;

// Render-thread attribution scope; keep the creating GL context current until
// destruction. The table and optional target owner must outlive this scope.
// GBufferPass leases storage during deferred submission, including on exceptions.
// Completion requires detachment, lease release and complete deferred coverage.
// Later contributors need their own coverage before bundle publication.
// Construction performs no GL work; table-only scopes cannot attach or complete.
class GBufferDiagnosticCapture {
public:
    explicit GBufferDiagnosticCapture(DiagnosticDrawTable& table);
    // An optional distinct target records forward foliage contributors, never
    // overwriting deferred identities. Both targets and the table outlive the scope.
    GBufferDiagnosticCapture(DiagnosticTargets& targets,
                             DiagnosticDrawTable& table,
                             DiagnosticTargets* forward_targets = nullptr,
                             DiagnosticForwardPresence* forward_presence = nullptr);
    ~GBufferDiagnosticCapture();
    GBufferDiagnosticCapture(const GBufferDiagnosticCapture&) = delete;
    GBufferDiagnosticCapture& operator=(const GBufferDiagnosticCapture&) = delete;
    static GBufferDiagnosticCapture* Current();
    bool attach(const GBuffer& gbuffer, const DiagnosticExtent& extent);
    void detach();
    void before_destroy(const GBuffer& gbuffer);
    // An aborted frame is never eligible for publication, even if its table is empty.
    void abort() noexcept;
    bool complete() const;
    // Detached storage can be displayed with unsupported records hatched. This
    // does not certify identity coverage; publication must still use complete().
    bool snapshot_ready() const;
    // Const diagnostic: sticky capture failure, including retirement and unwinding.
    bool attachment_failed() const noexcept;
    // Sticky submission refusal, separate from unsupported producer coverage.
    bool refused() const;
    bool deferred_attached() const;
    // Adapter bridge for forward passes. The caller retains both objects until detach.
    bool attach_forward(std::uint32_t framebuffer,
                        std::uint32_t color_texture,
                        const DiagnosticExtent& extent);
    // The same for a target of a backend other than OpenGL.
    bool attach_forward(Rhi::TargetHandle target, const DiagnosticExtent& extent);
    // On such a backend: the target whose draws take the identity output, the image that
    // the output goes to, and whether the program writes identities of this capture.
    Rhi::TargetHandle attached_target() const;
    Rhi::TextureHandle plane() const;
    bool writes_ids(Rhi::ProgramHandle program) const;
    // Such a backend has no current program to ask for, so its draws name the one that
    // write_current() and clear_current_identity() mean.
    void use(Rhi::ProgramHandle program) noexcept;
    // Upper bound on diagnostic programs one capture compiles. A fully populated frame needs
    // one program per producer: four deferred geometry programs (chunk, instanced static,
    // skinned, impostor refusal), authored statics, plant procgen, ground decals, the weather
    // overlay, particles, glass, waterfall and water. The rest is headroom for new producers;
    // a test counts the producer call sites against this bound.
    static constexpr std::size_t kMaxVariants = 16;
    // zero_ids preserves an uninstrumented fragment's discard/depth behaviour,
    // but writes zero for every surviving fragment. Variant failures refuse display.
    Shader* variant(Shader* shader,
                    bool ladder,
                    const std::vector<std::string>& feedback_varyings = {},
                    bool zero_ids = false);
    void write(const Shader& shader, const DiagnosticSubmission& submission);
    void write_current(const DiagnosticSubmission& submission);
    // Refused/uncovered fallback draws must not inherit the preceding identity.
    // No-op unless a variant owned by this capture is currently bound.
    void clear_current_identity();
    void unsupported(std::string_view producer,
                     std::uint32_t lod = 0,
                     DiagnosticOwnership ownership = DiagnosticOwnership::Live,
                     DiagnosticPass pass = DiagnosticPass::GBuffer);

private:
    struct State;
    static void SetCurrent(GBufferDiagnosticCapture* capture);
    bool attach_target(std::uint32_t framebuffer,
                       std::uint32_t position,
                       bool authored,
                       const DiagnosticExtent& extent,
                       bool forward);
    bool attach_device(Rhi::PassResources& device,
                       Rhi::TargetHandle target,
                       Rhi::TextureHandle position,
                       const DiagnosticExtent& extent,
                       bool forward);
    bool attached(bool ok);
    void detach_target();
    void detach_device();
    void sample_forward_presence() noexcept;
    void forward_presence_unavailable() noexcept;
    std::unique_ptr<State> state_;
};

// Optional explicit attachment scope, nested inside its active capture's lifetime.
class GBufferDiagnosticAttachment {
public:
    GBufferDiagnosticAttachment(const GBuffer& gbuffer, const DiagnosticExtent& extent);
    GBufferDiagnosticAttachment(std::uint32_t framebuffer,
                                std::uint32_t color_texture,
                                const DiagnosticExtent& extent);
    GBufferDiagnosticAttachment(Rhi::TargetHandle target, const DiagnosticExtent& extent);
    ~GBufferDiagnosticAttachment();
    GBufferDiagnosticAttachment(const GBufferDiagnosticAttachment&) = delete;
    GBufferDiagnosticAttachment& operator=(const GBufferDiagnosticAttachment&) = delete;

private:
    GBufferDiagnosticCapture* capture_;
    int exceptions_ = 0;
};
// Publish only a complete registry group. Notify diagnostic leases before retirement.
void CreateGBufferTargets(GBuffer& gbuffer,
                          RenderResourceRegistry& registry,
                          u32 width,
                          u32 height,
                          bool authored = false);
void DestroyGBufferTargets(GBuffer& gbuffer, RenderResourceRegistry& registry);
} // namespace Luminumbra::Rendering
