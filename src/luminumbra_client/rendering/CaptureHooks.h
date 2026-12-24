#pragma once

#include "rhi/GpuProfiling.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace Luminumbra::Rendering {

enum class CaptureBackend {
    MarkerOnly,
    RenderDoc,
    PIX,
    Nsight,
    RGP
};

struct CaptureRequest {
    std::string scenario;
    CaptureBackend preferred_backend = CaptureBackend::RenderDoc;
    Rhi::GraphicsApi graphics_api = Rhi::GraphicsApi::OpenGL;
};

struct CaptureResult {
    std::string backend;
    std::string marker;
    bool capture_started = false;
    std::string diagnostic;
};

std::string CaptureBackendName(CaptureBackend backend);

// The marker-only fallback: emits the "luminumbra.capture.ready:<scenario>:<backend>"
// handshake string without triggering an SDK. Always available, headless-safe.
CaptureResult BuildCaptureReadyMarker(const CaptureRequest& request);

// External means the tool can capture this API under user control. Only a
// complete, callable trigger can upgrade that route to Programmatic.
enum class CaptureSupport {
    Unsupported,
    External,
    Programmatic,
    MarkerOnly
};

CaptureSupport CaptureToolSupport(CaptureBackend backend, Rhi::GraphicsApi graphics_api);

// An in-progress frame capture bracket. active == a real SDK capture was started;
// otherwise the caller should emit the marker (BuildCaptureReadyMarker) instead.
struct FrameCaptureSession {
    bool active = false;
    std::string backend; // the SDK name when an SDK started it, else the requested backend name
    std::string marker;  // the capture-ready marker (always populated)
    std::string diagnostic;
    // which SDK's End must close this bracket (MarkerOnly when !active).
    CaptureBackend sdk_backend = CaptureBackend::MarkerOnly;
    // the capture target handed to the SDK at Begin. PIX reports no path
    // back at End (unlike RenderDoc's GetCapture), so this is its only record.
    std::string requested_capture_file;
    Rhi::GraphicsApi graphics_api = Rhi::GraphicsApi::OpenGL;
    long (*pix_end)(int discard) = nullptr;
    std::uint32_t previous_captures = 0;
    std::optional<std::string> previous_template = {};
};

struct FrameCaptureResult {
    bool capture_started = false; // true iff a real SDK capture ran end to end
    std::string backend;
    std::string marker;
    std::string capture_file; // reported .rdc or requested .wpix path on success
    std::string diagnostic;
};

// Whether a real in-app capture SDK for `backend` is present in THIS process.
bool IsCaptureSdkAvailable(CaptureBackend backend,
                           Rhi::GraphicsApi graphics_api = Rhi::GraphicsApi::OpenGL);

// Begin a real frame capture if the requested SDK is available (setting the
// capture-file path template to `capture_dir`/<scenario>). If none is available,
// the returned session has active == false and carries the marker to emit. Draw
// the frame to capture, then call EndFrameCapture.
FrameCaptureSession BeginFrameCapture(const CaptureRequest& request,
                                      const std::string& capture_dir);

// End the capture started by BeginFrameCapture and report the result (including
// the.rdc path via the SDK). Safe to call when !session.active (returns a
// marker-only result with capture_started == false).
FrameCaptureResult EndFrameCapture(FrameCaptureSession& session);

// -----------------------------------------------------------------------------
// minimal locally-declared PIX / Nsight trigger surfaces. These are OUR
// declarations (the SDK headers are not vendored), shared with the tests so the
// injected doubles match the exact ABI the production code calls through.
// -----------------------------------------------------------------------------

// Minimal local mirror of pix3.h's PIXCaptureParameters GPU-capture member.
// Only GpuCaptureParameters.FileName is read under PIX_CAPTURE_GPU; the pad
// keeps this at least as large as the SDK union so the callee never reads past
// our storage.
struct PixCaptureParameters {
    const wchar_t* gpu_capture_file_name = nullptr;
    std::array<unsigned long long, 8> reserved_pad{};
};

// Match the PIXBeginCapture2 / PIXEndCapture wrapper signatures. The Windows
// adapter resolves the GPU-specific exports on the already injected module.
struct PixCaptureApi {
    long (*BeginCapture)(unsigned long flags, const PixCaptureParameters* params) = nullptr;
    long (*EndCapture)(int discard) = nullptr;
};

// The Nsight trigger bracket shape (there is no public in-process ABI to
// mirror: the injected interception layer exports no documented programmatic
// trigger -- that needs the NGFX Injection SDK, not vendored). The real leg is
// module detection only; this struct is what the test seam injects and what a
// future NGFX wire-up fills in. Returns 1 on success (RenderDoc's convention).
struct NsightCaptureApi {
    unsigned int (*BeginCapture)() = nullptr;
    unsigned int (*EndCapture)() = nullptr;
};

namespace detail {
// Test seam: inject a fake RENDERDOC_API_1_x_x* (passed as void* so the
// public header stays free of the RenderDoc header) so the capture integration
// logic runs against a double, exercising the exact production Begin/End code
// path without a real RenderDoc DLL. Pass nullptr to reset to real loading.
void SetRenderDocApiForTesting(void* renderdoc_api);
// Test seams, cloning the RenderDoc one: inject a fake PixCaptureApi*
// / NsightCaptureApi* (as void*, matching the seam shape above) so the full
// Begin/End bracket runs against a double without either SDK installed. Pass
// nullptr to reset to real module detection.
void SetPixApiForTesting(void* pix_api);
void SetNsightApiForTesting(void* nsight_api);
} // namespace detail

} // namespace Luminumbra::Rendering
