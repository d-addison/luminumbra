#pragma once

#include "SceneDraw.h"

#include <memory>
#include <optional>

namespace Luminumbra::Rendering {
struct RenderContext;
struct ScentFieldRenderMirror;
class GBufferDiagnosticAttachment;

namespace Rhi {

class DecalDraw {
public:
    static constexpr HistoryClass history_class = HistoryClass::Other;

    DecalDraw();
    ~DecalDraw();
    void init_buffers();
    void destroy_buffers();
    void update_scent(const ScentFieldRenderMirror&);
    bool active() const {
        return active_;
    }
    Vec2 origin() const {
        return origin_;
    }
    float inverse_span() const {
        return inverse_span_;
    }
    std::optional<SceneDraw>
    prepare(const RenderContext&, ProgramHandle, std::optional<GBufferDiagnosticAttachment>&);

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
    bool active_ = false;
    Vec2 origin_{};
    float inverse_span_ = 0;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
