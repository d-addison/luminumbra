#pragma once

#include "CaptureManifest.h"
#include "DiagnosticDrawTable.h"
#include "DiagnosticTargets.h"
#include "GBufferTargets.h"

#include <memory>
#include <span>
#include <utility>

namespace Luminumbra::Rendering {

// Validate the whole capture before its image or manifest can be replaced.
// symlink_status treats even dangling links as occupied. Publication still uses
// the bundle writer's exclusive creates. Callers must hold a destination
// reservation across this check and every subsequent payload write. Sidecars
// are the capture-specific reports and verdicts the caller writes beside the
// image (frame-scan report and health, benchmark failure report); each must be
// vacant too, so no writer is admitted that would truncate one of them.
inline bool
DiagnosticCaptureDestinationAvailable(const std::filesystem::path& capture,
                                      const DiagnosticCaptureOptions& options,
                                      bool owns_reservation = false,
                                      std::span<const std::filesystem::path> sidecars = {}) {
    if (!options.enabled) {
        return true;
    }
    if (capture.empty() || capture.filename().empty()) {
        return false;
    }
    const auto vacant = [](const std::filesystem::path& path) {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        return status.type() == std::filesystem::file_type::not_found &&
               (!error || error == std::errc::no_such_file_or_directory);
    };
    auto marker = CaptureManifestPath(capture);
    marker += ".lck";
    if (!owns_reservation && !vacant(marker)) {
        return false;
    }
    auto manifest = CaptureManifestPath(capture);
    if (!vacant(capture) || !vacant(manifest)) {
        return false;
    }
    manifest += ".tmp";
    if (!vacant(manifest)) {
        return false;
    }
    // Eight fixed bundle/staging names and at most one optional probe.
    for (const auto* suffix : {".albedo.pfm",
                               ".normal.pfm",
                               ".depth.pfm",
                               ".material.pfm",
                               ".ids.bin",
                               ".draws.json",
                               ".diagnostics.json",
                               ".diagnostics.json.pending"}) {
        auto member = capture;
        member += suffix;
        if (!vacant(member)) {
            return false;
        }
    }
    if (options.probe) {
        const auto& coordinates = options.probe.value();
        auto probe = capture;
        probe += ".probe-" + std::to_string(coordinates[0]) + "-" + std::to_string(coordinates[1]) +
                 ".json";
        if (!vacant(probe)) {
            return false;
        }
    }
    for (const auto& sidecar : sidecars) {
        if (sidecar.empty() || !vacant(sidecar)) {
            return false;
        }
    }
    return true;
}

// Admission includes the identity target, the core's largest plane and workspace,
// retained RGB capture pixels, one 64 KiB decode row and a conservative 128 MiB
// bound for the draw registry.
// No image allocation or GL call precedes the overflow-safe size check.
inline bool DiagnosticReadbackBudget(const DiagnosticExtent& extent, std::size_t& retained) {
    constexpr std::size_t limit = 512U * 1024U * 1024U;
    constexpr std::size_t registry = 128U * 1024U * 1024U;
    constexpr std::size_t workspace = 64U * 1024U * 1024U + 4096U;
    constexpr std::size_t row = 16384U * 4U;
    if (extent.width == 0 || extent.height == 0 || extent.width > 16384 || extent.height > 16384 ||
        extent.width > 16777216U / extent.height) {
        return false;
    }
    const auto pixels = static_cast<std::size_t>(extent.width) * extent.height;
    if (pixels > (limit - registry - workspace - row) / (2U * sizeof(DiagnosticId) + 3U)) {
        return false;
    }
    retained = registry + row + pixels * (sizeof(DiagnosticId) + 3U);
    return true;
}

// Compatibility for the scenario sky-mask reader.
using DiagnosticGlSource = Rhi::DiagnosticSource;

// One frame's scope and storage. Publication detaches the scope but retains the
// immutable targets/table for sibling images of this same completed frame.
class DiagnosticFrameCapture {
public:
    static bool Admitted(const DiagnosticExtent& extent, std::size_t& retained) {
        return DiagnosticReadbackBudget(extent, retained) &&
               Rhi::diagnostic_readback_supported(extent);
    }
    explicit DiagnosticFrameCapture(const DiagnosticExtent& extent) {
        std::size_t retained = 0;
        if (Admitted(extent, retained)) {
            scope_ = std::make_unique<GBufferDiagnosticCapture>(targets_, draws_);
        }
    }
    // Observation is GL-free; publication must use the mutating overload first.
    bool ready() const {
        return scope_ ? scope_->complete() : identity_complete_;
    }
    bool ready() {
        if (scope_) {
            scope_->detach();
        }
        return std::as_const(*this).ready();
    }
    bool finish(const std::filesystem::path& path,
                const DiagnosticCaptureOptions& options,
                DiagnosticBundleFrame& frame,
                const GBuffer& gbuffer) {
        auto ending = std::move(scope_);
        if (!options.enabled) {
            return true;
        }
        if (ending) {
            ending->detach();
            identity_complete_ = ending->complete();
        }
        frame.identity_complete = identity_complete_;
        if (!DiagnosticReadbackBudget(frame.extent, frame.staging_bytes)) {
            return false;
        }
        Rhi::DiagnosticSource source(gbuffer, targets_, frame.extent);
        return WriteDiagnosticBundle(path, options, frame, draws_, source);
    }

private:
    DiagnosticTargets targets_;
    DiagnosticDrawTable draws_;
    std::unique_ptr<GBufferDiagnosticCapture> scope_;
    bool identity_complete_ = false;
};
} // namespace Luminumbra::Rendering
