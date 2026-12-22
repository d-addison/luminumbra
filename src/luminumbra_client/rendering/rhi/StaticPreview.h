#pragma once

#include "GraphicsDevice.h"

#include <memory>
#include <string>
#include <string_view>

namespace Luminumbra::Kit {
struct TextureSupport;
}

namespace Luminumbra::Rendering {
struct GBuffer;
struct RenderContext;
struct StaticFrame;
struct StaticInspection;

namespace Rhi {

// Exclusive, hidden, single-buffer host. Construct before the passes and keep
// it current until their last resource has been retired on the owning thread.
class StaticPreview {
public:
    explicit StaticPreview(bool require_software, std::string_view renderer_pin = {});
    ~StaticPreview();
    StaticPreview(const StaticPreview&) = delete;
    StaticPreview& operator=(const StaticPreview&) = delete;

    static std::string module_path();
    void make_current() const noexcept;
    Kit::TextureSupport kit_texture_support() const;
    void check_initialization() const;
    void begin_frame(RenderContext& context, const GBuffer& gbuffer) const;
    void read_specular(StaticInspection& inspection, Extent extent) const;
    // Leaves the geometry target selected for subsequent diagnostic reads.
    void read_frame(const GBuffer& gbuffer,
                    TargetHandle display,
                    StaticFrame& frame,
                    StaticInspection* inspection) const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
