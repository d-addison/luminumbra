#pragma once

#include "SceneDraw.h"

#include <memory>
#include <optional>

namespace Luminumbra::Rendering {
struct RenderContext;
struct ScentFieldRenderMirror;
class TraceFieldRenderMirror;
class GBufferDiagnosticAttachment;

namespace Rhi {

// Borrowed until the next publication. The decal pass owns the shared texture.
struct TraceView {
    const TraceFieldRenderMirror* mirror = nullptr;
    const RenderResourceRegistry* resources = nullptr;
    TextureHandle texture;
};

class DecalDraw {
public:
    static constexpr HistoryClass history_class = HistoryClass::Other;

    DecalDraw();
    ~DecalDraw();
    void init_buffers();
    void destroy_buffers();
    void update_scent(const ScentFieldRenderMirror&);
    TraceView update_traces(const TraceFieldRenderMirror&);
    bool traces_active() const {
        return traces_active_;
    }
    bool active() const {
        return active_;
    }
    Vec2 origin() const {
        return origin_;
    }
    float inverse_span() const {
        return inverse_span_;
    }
    std::optional<SceneDraw> prepare(const RenderContext&,
                                     ProgramHandle,
                                     std::optional<GBufferDiagnosticAttachment>&,
                                     bool traces);

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
    bool active_ = false;
    bool traces_active_ = false;
    Vec2 origin_{};
    float inverse_span_ = 0;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
