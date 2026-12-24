#pragma once

#include "../../DiagnosticDrawTable.h"
#include "../../GBufferTargets.h"
#include "../../Shader.h"

#include <optional>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Attaches a running diagnostic capture to the target of one forward draw, and names the
// program that then draws it. Without a capture this does nothing.
class ForwardIdentities {
public:
    ForwardIdentities(ProgramHandle ordinary, Shader* source, TargetHandle target, Extent extent)
        : program_(ordinary) {
        auto* capture = GBufferDiagnosticCapture::Current();
        if (!capture)
            return;
        attachment_.emplace(target, DiagnosticExtent{extent.width, extent.height});
        if (const auto* variant = capture->variant(source, false))
            program_ = variant->handle();
        capture->use(program_);
    }
    ProgramHandle program() const {
        return program_;
    }

private:
    ProgramHandle program_;
    std::optional<GBufferDiagnosticAttachment> attachment_;
};
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
