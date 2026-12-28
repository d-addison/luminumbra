#pragma once

#include "../DiagnosticCapture.h"
#include "../RenderResourceHandles.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace Luminumbra::Rendering {
struct GBuffer;
}

namespace Luminumbra::Rendering::Rhi {

class PassResources;

// Render-thread owner; every operation and lease release requires the creating
// context's thread. Before attaching texture() to ANY caller framebuffer, acquire
// a lease and keep it until every attachment it protects has been detached.
// The owner must outlive its leases. Destruction with live leases asserts in debug
// builds and terminates in all builds, before deleting any GL storage.
class DiagnosticTargets {
public:
    DiagnosticTargets() = default;
    DiagnosticTargets(const DiagnosticTargets&) = delete;
    DiagnosticTargets& operator=(const DiagnosticTargets&) = delete;
    class AttachmentLease {
    public:
        AttachmentLease() = default;
        // An empty target or saturated count returns an empty lease, without GL.
        explicit AttachmentLease(DiagnosticTargets& owner) {
            if ((owner.texture_ != 0 || owner.image_) &&
                owner.leases_ != std::numeric_limits<std::size_t>::max()) {
                ++owner.leases_;
                owner_ = &owner;
            }
        }
        AttachmentLease(const AttachmentLease&) = delete;
        AttachmentLease& operator=(const AttachmentLease&) = delete;
        AttachmentLease(AttachmentLease&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)) {}
        AttachmentLease& operator=(AttachmentLease&& other) noexcept {
            if (this != &other) {
                reset();
                owner_ = std::exchange(other.owner_, nullptr);
            }
            return *this;
        }
        ~AttachmentLease() {
            reset();
        }
        explicit operator bool() const {
            return owner_ != nullptr;
        }
        std::uint32_t texture() const {
            return owner_ != nullptr ? owner_->texture_ : 0;
        }
        TextureHandle image() const {
            return owner_ != nullptr ? owner_->image_ : TextureHandle{};
        }
        // Detach protected caller attachments BEFORE release, including before
        // move-assignment over a live lease. Repeated release is harmless.
        void reset() {
            if (owner_ != nullptr) {
                --owner_->leases_;
                owner_ = nullptr;
            }
        }

    private:
        DiagnosticTargets* owner_ = nullptr;
    };

    [[nodiscard]] AttachmentLease acquire_attachment_lease() {
        return AttachmentLease{*this};
    }
    ~DiagnosticTargets();
    // Off performs no device work when empty. Refusal retains old storage.
    bool ensure(bool enabled, const DiagnosticExtent& extent, std::uint32_t draw_buffers = 1);
    [[nodiscard]] bool reset();

    // Transitional read-only aliases for the direct inspector and GL fixtures.
    std::uint32_t texture() const {
        return texture_;
    }
    std::uint32_t framebuffer() const {
        return framebuffer_;
    }
    // The same storage on a backend other than OpenGL, which gives it no name.
    TextureHandle image() const {
        return image_;
    }
    DiagnosticExtent extent() const {
        return extent_;
    }

private:
    bool ensure_image(PassResources& device, const DiagnosticExtent& extent);
    bool texture_bound() const;
    bool image_bound() const;
    std::size_t leases_ = 0;
    std::uint32_t texture_ = 0;
    std::uint32_t framebuffer_ = 0;
    TextureHandle image_{};
    DiagnosticExtent extent_{};
};

// Capability check follows the host's bounded staging admission.
[[nodiscard]] bool diagnostic_readback_supported(const DiagnosticExtent& extent);

// Synchronous, bottom-first transport into the bundle core's single plane.
// RGBA8 normal/material decoding uses only one row, bounded to 64 KiB.
class DiagnosticSource final : public DiagnosticBundleSource {
public:
    DiagnosticSource(const GBuffer& gbuffer,
                     const DiagnosticTargets& targets,
                     DiagnosticExtent extent)
        : gbuffer_(gbuffer)
        , targets_(targets)
        , extent_(extent) {}
    bool read_aov(DiagnosticAov aov, std::span<float> samples) override;
    bool read_ids(std::span<DiagnosticId> pixels) override;

private:
    bool shape(std::size_t count, std::size_t channels) const;
    const GBuffer& gbuffer_;
    const DiagnosticTargets& targets_;
    DiagnosticExtent extent_;
};

} // namespace Luminumbra::Rendering::Rhi
