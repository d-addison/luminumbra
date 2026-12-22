#pragma once

#include "../FarWorldReplay.h"
#include "../RenderContext.h"
#include "../RenderHistory.h"

#include <filesystem>
#include <memory>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;
class Shader;

// TAAU resolve pass extracted from RenderPipeline. Owns the resolve shader and
// transient FBO; the two history textures remain registry-owned.
class TaauPass {
public:
    TaauPass();
    ~TaauPass();

    void init_shader(const std::filesystem::path& root_path);
    void init(RenderResourceRegistry& registry, u32 width, u32 height);
    void resize(RenderResourceRegistry& registry, u32 width, u32 height);
    // Call inside the replay GL guard, before dispatching a frozen resolve.
    bool prepare_replay(RenderResourceRegistry& registry);
    // Release scratch storage after the replay GL guard has restored its objects.
    void release_replay(RenderResourceRegistry& registry);
    void destroy(RenderResourceRegistry& registry);
    void reset_shader();
    void invalidate_history(HistoryReset reason = HistoryReset::CameraCut);
    bool history_valid() const noexcept {
        return m_planes.read(HistoryResource::Color) && m_planes.read(HistoryResource::Depth) &&
               m_planes.read(HistoryResource::Motion);
    }
    void execute(const RenderContext& ctx, const TaauHistoryState* frozen = nullptr);
    TaauHistoryState history_state() const noexcept {
        return {{m_history[0], m_history[1]}, m_history_write, history_valid()};
    }
    bool replay_available() const noexcept {
        return m_replay_output != 0 && static_cast<bool>(m_replay_fbo);
    }

private:
    std::unique_ptr<Shader> m_shader;
    RenderResourceRegistry* m_registry = nullptr;
    Rhi::TargetHandle m_fbo{}, m_replay_fbo{};
    Rhi::TextureHandle m_images[2]{}, m_scratch{};
    // Replay still snapshots legacy names. They only identify the original pair.
    u32 m_replay_output = 0;     // Scratch resolve; never aliases either history texture.
    u32 m_history[2] = {0u, 0u}; // RGBA16F resolved-color history (ping-pong)
    int m_history_write = 0;
    RenderHistory m_planes{1};
};

} // namespace Luminumbra::Rendering
