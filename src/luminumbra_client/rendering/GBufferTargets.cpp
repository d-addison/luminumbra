#include "GBufferTargets.h"
#include "rhi/GBufferDraw.h"

#include <exception>

namespace Luminumbra::Rendering {
namespace {
GBufferDiagnosticCapture*& ActiveCapture() {
    static thread_local GBufferDiagnosticCapture* capture = nullptr;
    return capture;
}
} // namespace

GBufferDiagnosticCapture* GBufferDiagnosticCapture::Current() {
    return ActiveCapture();
}

void GBufferDiagnosticCapture::SetCurrent(GBufferDiagnosticCapture* capture) {
    ActiveCapture() = capture;
}

GBufferDiagnosticAttachment::GBufferDiagnosticAttachment(const GBuffer& gbuffer,
                                                         const DiagnosticExtent& extent)
    : capture_(GBufferDiagnosticCapture::Current()) {
    if (capture_) {
        exceptions_ = std::uncaught_exceptions();
    }
    if (capture_ && !capture_->attach(gbuffer, extent)) {
        capture_ = nullptr;
    }
}

GBufferDiagnosticAttachment::~GBufferDiagnosticAttachment() {
    if (capture_) {
        try {
            capture_->detach();
        } catch (...) {
            capture_->abort();
        }
        if (std::uncaught_exceptions() > exceptions_) {
            capture_->abort();
        }
    }
}

GBufferDiagnosticAttachment::GBufferDiagnosticAttachment(std::uint32_t framebuffer,
                                                         std::uint32_t color_texture,
                                                         const DiagnosticExtent& extent)
    : capture_(GBufferDiagnosticCapture::Current()) {
    if (capture_) {
        exceptions_ = std::uncaught_exceptions();
        if (!capture_->attach_forward(framebuffer, color_texture, extent)) {
            capture_ = nullptr;
        }
    }
}

GBufferDiagnosticAttachment::GBufferDiagnosticAttachment(Rhi::TargetHandle target,
                                                         const DiagnosticExtent& extent)
    : capture_(GBufferDiagnosticCapture::Current()) {
    if (capture_) {
        exceptions_ = std::uncaught_exceptions();
        if (!capture_->attach_forward(target, extent)) {
            capture_ = nullptr;
        }
    }
}

void CreateGBufferTargets(
    GBuffer& gbuffer, RenderResourceRegistry& registry, u32 width, u32 height, bool authored) {
    Rhi::create_gbuffer(gbuffer, registry, {width, height}, authored);
}

void DestroyGBufferTargets(GBuffer& gbuffer, RenderResourceRegistry& registry) {
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        capture->before_destroy(gbuffer);
    }
    Rhi::destroy_gbuffer(gbuffer, registry);
}

} // namespace Luminumbra::Rendering
