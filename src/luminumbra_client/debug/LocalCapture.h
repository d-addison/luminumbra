#pragma once

#include "debug/DeveloperConsole.h"
#include "debug/GpuInspector.h"
#include "rendering/CaptureHooks.h"
#include "rendering/CaptureManifest.h"

namespace Luminumbra::Client::Debug {

struct CaptureObservation {
    std::string revision;
    std::string version;
    std::string vendor;
    std::string renderer;
    bool software = false;
    double render_scale = 1;
    bool wireframe = false;
    Rendering::CaptureManifestInput camera;
    std::optional<luminumbra::core::InspectorPanelSnapshot> hud;
    GpuInspection gpu;
};

// One render-thread transaction. Only a newly created directory is owned.
// The manifest is written last. Limit includes the manifest and every artifact.
class LocalCapture {
public:
    static constexpr std::size_t kByteLimit = 256 * 1024 * 1024;
    LocalCapture() = default;
    LocalCapture(const LocalCapture&) = delete;
    LocalCapture& operator=(const LocalCapture&) = delete;
    ~LocalCapture();

    bool
    Begin(const std::filesystem::path& directory, BundleMode mode, std::size_t limit = kByteLimit);
    CommandResult Finish(const CaptureObservation& frame, const DeveloperConsole& console);
    static bool Verify(const std::filesystem::path& directory, std::size_t limit = kByteLimit);

private:
    void Cancel();
    std::filesystem::path m_directory;
    BundleMode m_mode = BundleMode::Public;
    std::size_t m_limit = 0;
    Rendering::FrameCaptureSession m_session;
};

} // namespace Luminumbra::Client::Debug
