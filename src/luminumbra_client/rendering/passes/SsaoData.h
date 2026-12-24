#pragma once

#include "../RenderResourceHandles.h"

#include <glm/glm.hpp>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {

class Shader;
class RenderResourceRegistry;

struct SSAOData {
    RenderResourceRegistry* owner = nullptr;
    Rhi::OcclusionTargets targets{};
    Rhi::TextureHandle noise{};
    std::vector<glm::vec3> kernel;
    std::unique_ptr<Shader> ssaoShader;
    std::unique_ptr<Shader> blurShader;
    // Render-optimization (ssao-gtao): XeGTAO horizon-slice AO, selected when
    // ssao_quality > 0. Renders into the same FBOs as the legacy SSAO so the blur
    // + lighting AO tap are unchanged. Null/quality 0 -> legacy ssaoShader path.
    std::unique_ptr<Shader> gtaoShader;
    // ssao_quality 3 = HALF-RES GTAO: render GTAO into a 1/2-per-axis FBO (1/4 the
    // fragments) then joint-bilateral depth-aware upsample to full res (this replaces
    // the box blur on that path). The AO budget holds even on dense views.
    u32 halfW = 0, halfH = 0;
    std::unique_ptr<Shader> upsampleShader;
};

} // namespace Luminumbra::Rendering
