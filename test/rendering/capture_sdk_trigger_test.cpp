#include "gtest/gtest.h"

#include <filesystem>
#include <string>

// the PIX + Nsight trigger legs under test. Neither
// SDK is installed on the gate box, so (exactly like 's RenderDoc double
// in render_capture_test.cpp) these tests inject fake api structs through the
// production seams and run the EXACT production Begin/End code path against
// them -- zero skips. The untested remainder is only the real module-detection
// success branch (needs a live PIX / Nsight injection), documented, not skipped.
#include "rendering/CaptureHooks.h"

namespace fs = std::filesystem;

namespace {

#ifndef LUMINUMBRA_TEST_ARTIFACT_DIR
#define LUMINUMBRA_TEST_ARTIFACT_DIR "."
#endif

std::string ArtifactDir() {
    return (fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "capture_sdk_trigger").string();
}

// PIX double: OpenGL must refuse capture even with a successful injected API.

struct FakePixState {
    int begin_calls = 0;
    int end_calls = 0;
    unsigned long last_flags = 0;
    int last_discard = -1;
    std::wstring last_file;
    long begin_result = 0; // S_OK
    long end_result = 0;   // S_OK
};

FakePixState& FakePix() {
    static FakePixState state;
    return state;
}

long FakePixBeginCapture(unsigned long flags,
                         const Luminumbra::Rendering::PixCaptureParameters* params) {
    ++FakePix().begin_calls;
    FakePix().last_flags = flags;
    if (params != nullptr && params->gpu_capture_file_name != nullptr) {
        FakePix().last_file = params->gpu_capture_file_name;
    }
    return FakePix().begin_result;
}

long FakePixEndCapture(int discard) {
    ++FakePix().end_calls;
    FakePix().last_discard = discard;
    return FakePix().end_result;
}

// --- Nsight double: the header's NsightCaptureApi bracket shape (1 == ok). ---

struct FakeNsightState {
    int begin_calls = 0;
    int end_calls = 0;
    unsigned int begin_result = 1u;
    unsigned int end_result = 1u;
};

FakeNsightState& FakeNsight() {
    static FakeNsightState state;
    return state;
}

unsigned int FakeNsightBeginCapture() {
    ++FakeNsight().begin_calls;
    return FakeNsight().begin_result;
}

unsigned int FakeNsightEndCapture() {
    ++FakeNsight().end_calls;
    return FakeNsight().end_result;
}

} // namespace

TEST(RenderCaptureSdkTrigger, PixLegReportsUnsupportedOnOpenGL) {
    namespace R = Luminumbra::Rendering;
    FakePix() = FakePixState{};
    R::PixCaptureApi fake;
    fake.BeginCapture = &FakePixBeginCapture;
    fake.EndCapture = &FakePixEndCapture;
    R::detail::SetPixApiForTesting(&fake);

    const bool available = R::IsCaptureSdkAvailable(R::CaptureBackend::PIX);

    R::CaptureRequest request;
    request.scenario = "pix unsupported";
    request.preferred_backend = R::CaptureBackend::PIX;
    const auto marker = R::BuildCaptureReadyMarker(request);
    R::FrameCaptureSession session = R::BeginFrameCapture(request, ArtifactDir());
    const bool began_active = session.active;
    const std::string began_backend = session.backend;
    R::FrameCaptureResult result = R::EndFrameCapture(session);

    // A public session can outlive its originating bracket. Even an active
    // PIX session and a successful EndCapture must not certify a GL capture.
    session.active = true;
    session.sdk_backend = R::CaptureBackend::PIX;
    session.requested_capture_file = "stale.wpix";
    const auto stale = R::EndFrameCapture(session);

    // Reset the injection while `fake` is still alive (a stack local); every
    // assertion below runs against captured values, so no early return can
    // leave a dangling injected pointer.
    R::detail::SetPixApiForTesting(nullptr);

    EXPECT_FALSE(available);
    EXPECT_FALSE(session.active);
    EXPECT_FALSE(stale.capture_started);
    EXPECT_TRUE(stale.capture_file.empty());
    EXPECT_EQ(stale.marker, marker.marker);
    EXPECT_EQ(stale.diagnostic, result.diagnostic);
    EXPECT_EQ(marker.diagnostic, result.diagnostic);
    EXPECT_NE(result.diagnostic.find("unsupported"), std::string::npos);
    EXPECT_FALSE(began_active);
    EXPECT_EQ(began_backend, "PIX");
    EXPECT_FALSE(result.capture_started);
    EXPECT_EQ(result.backend, "PIX");
    EXPECT_EQ(FakePix().begin_calls, 0);
    EXPECT_EQ(FakePix().end_calls, 0);
    EXPECT_TRUE(result.capture_file.empty());
    EXPECT_NE(result.diagnostic.find("OpenGL"), std::string::npos);
    EXPECT_NE(result.diagnostic.find("RenderDoc"), std::string::npos);
    EXPECT_NE(result.diagnostic.find("Nsight"), std::string::npos);
}

TEST(RenderCaptureSdkTrigger, NsightTriggerLive) {
    namespace R = Luminumbra::Rendering;
    FakeNsight() = FakeNsightState{};
    R::NsightCaptureApi fake;
    fake.BeginCapture = &FakeNsightBeginCapture;
    fake.EndCapture = &FakeNsightEndCapture;
    R::detail::SetNsightApiForTesting(&fake);

    const bool available = R::IsCaptureSdkAvailable(R::CaptureBackend::Nsight);

    R::CaptureRequest request;
    request.scenario = "nsight trigger live";
    request.preferred_backend = R::CaptureBackend::Nsight;
    R::FrameCaptureSession session = R::BeginFrameCapture(request, ArtifactDir());
    const bool began_active = session.active;
    const std::string began_backend = session.backend;
    R::FrameCaptureResult result = R::EndFrameCapture(session);

    R::detail::SetNsightApiForTesting(nullptr);

    EXPECT_TRUE(available) << "injected API should report the SDK available";
    EXPECT_TRUE(began_active);
    EXPECT_EQ(began_backend, "Nsight");
    EXPECT_TRUE(result.capture_started);
    EXPECT_EQ(result.backend, "Nsight");
    EXPECT_EQ(FakeNsight().begin_calls, 1);
    EXPECT_EQ(FakeNsight().end_calls, 1);
    // Nsight owns its capture output location; no path is reported back.
    EXPECT_TRUE(result.capture_file.empty()) << result.capture_file;
}

TEST(RenderCaptureSdkTrigger, FallbackWhenAbsent) {
    namespace R = Luminumbra::Rendering;
    R::detail::SetPixApiForTesting(nullptr);
    R::detail::SetNsightApiForTesting(nullptr);
    // With no injection this exercises the REAL detection path: neither
    // WinPixGpuCapturer.dll nor an Nsight interception module is loaded into
    // this gtest process -- an honest false, not a skip.
    EXPECT_FALSE(R::IsCaptureSdkAvailable(R::CaptureBackend::PIX));
    EXPECT_FALSE(R::IsCaptureSdkAvailable(R::CaptureBackend::Nsight));

    for (R::CaptureBackend backend : {R::CaptureBackend::PIX, R::CaptureBackend::Nsight}) {
        const std::string name = R::CaptureBackendName(backend);
        R::CaptureRequest request;
        request.scenario = "headless fallback";
        request.preferred_backend = backend;
        R::FrameCaptureSession session = R::BeginFrameCapture(request, ArtifactDir());
        EXPECT_FALSE(session.active) << name;
        EXPECT_NE(session.marker.find("luminumbra.capture.ready:headless_fallback:" + name),
                  std::string::npos)
            << session.marker;

        R::FrameCaptureResult result = R::EndFrameCapture(session);
        EXPECT_FALSE(result.capture_started) << name;
        EXPECT_TRUE(result.capture_file.empty()) << name;
        if (backend == R::CaptureBackend::PIX) {
            // PIX refuses OpenGL even when its SDK is injected.
            EXPECT_NE(result.diagnostic.find("D3D12 only"), std::string::npos);
        } else {
            EXPECT_NE(result.diagnostic.find("not linked"), std::string::npos) << result.diagnostic;
        }
    }
}
