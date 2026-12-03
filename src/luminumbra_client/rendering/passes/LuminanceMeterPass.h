#pragma once

#include "../AsyncReadbackRing.h"
#include "../AttributedGl.h"
#include "../RenderContext.h"

#include <filesystem>
#include <glad/glad.h>

namespace Luminumbra::Rendering {

// Shared compute-program helper used by the luminance meter and froxel passes.
AttributedGl::Program create_compute_program(const char* compute_source);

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
        return m_reduce_program != 0 && m_reduce_ssbo != 0;
    }
    // Returns false only when program initialization fails and metering must be
    // disabled to preserve the existing fallback behavior.
    bool execute(const RenderContext& ctx, const std::filesystem::path& root_path);
    bool initialized() const {
        return m_readback.initialized();
    }
    bool consume(const void** out_ptr, std::size_t* out_bytes) {
        return m_readback.consume(out_ptr, out_bytes);
    }
    void destroy();

private:
    bool ensure_reduce_program(const std::filesystem::path& root_path);

    AttributedGl::Program m_reduce_program{};
    u32 m_reduce_ssbo = 0;
    AsyncReadbackRing m_readback;
};

} // namespace Luminumbra::Rendering
