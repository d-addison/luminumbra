#pragma once

#include "../AsyncReadbackRing.h"
#include "../RenderContext.h"
#include "../RenderHistory.h"
#include "../rhi/Compute.h"
#include "../rhi/Program.h"

#include <filesystem>

namespace Luminumbra::Rendering {

// Shared compute-program helper used by the luminance meter and froxel passes.
Rhi::Program create_compute_program(const char* compute_source);

// GPU auto-exposure metering pass extracted from RenderPipeline. Its compute
// program, reduction SSBO, and asynchronous readback ring are pass-owned; the
// resolved scene texture arrives through RenderContext.
class LuminanceMeterPass {
public:
    LuminanceMeterPass();
    ~LuminanceMeterPass();

    // Builds the program and reduction SSBO during world entry, or execute builds
    // them lazily on the first metered frame when prewarm did not run. The readback
    // ring stays lazy; frozen replay never initializes through prewarm.
    bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);
    // Read-only diagnostic independent of the lazy readback ring's readiness.
    bool program_ready() const {
        return m_reduce_program && m_reduce_ssbo.handle();
    }
    // Returns false when initialization or submission fails and metering must be
    // disabled to preserve the existing fallback behavior.
    bool execute(const RenderContext& ctx, const std::filesystem::path& root_path);
    bool initialized() const {
        return m_readback.initialized();
    }
    bool consume(const void** out_ptr, std::size_t* out_bytes);
    HistoryState history_state() const {
        return m_history.state(HistoryResource::Exposure);
    }
    bool history_valid() const {
        return history_state().key.has_value();
    }
    void invalidate_history(HistoryReset reason) {
        if (InvalidatesHistory(HistoryResource::Exposure, reason))
            m_history.reset(reason);
    }
    void destroy();

private:
    bool ensure_reduce_program(const std::filesystem::path& root_path);

    Rhi::Program m_reduce_program{};
    Rhi::StorageBuffer m_reduce_ssbo;
    AsyncReadbackRing m_readback;
    RenderHistory m_history{1};
};

} // namespace Luminumbra::Rendering
