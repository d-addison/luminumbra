#pragma once

#include "../FarWorldReplay.h"
#include "../RenderContext.h"
#include "../RenderHistory.h"

#include <array>
#include <filesystem>
#include <memory>
#include <optional>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;
class Shader;

// TAAU resolve pass extracted from RenderPipeline. Owns the resolve shader and
// transient FBO; the color and depth pairs remain registry-owned.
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
    const std::unique_ptr<Shader>& shader() const {
        return m_shader;
    }
    void invalidate_history(HistoryReset reason = HistoryReset::ResolveChange);
    void invalidate_history(HistoryResource resource, HistoryReset reason);
    bool history_valid() const noexcept {
        return history_state().valid();
    }
    const RenderHistory& history() const {
        return m_history;
    }
    void execute(const RenderContext& ctx, const TaauHistoryState* frozen = nullptr);
    TaauHistoryState history_state() const noexcept {
        return {m_names,
                m_history_write,
                m_history.read(HistoryResource::Color),
                m_history.read(HistoryResource::Depth),
                m_history.next_write()};
    }
    bool replay_available() const noexcept {
        return m_replay_output != 0 && static_cast<bool>(m_replay_fbo);
    }

private:
    std::unique_ptr<Shader> m_shader;
    RenderResourceRegistry* m_registry = nullptr;
    Rhi::TargetHandle m_fbo{}, m_replay_fbo{};
    std::array<Rhi::TextureHandle, 2> m_images{}, m_depths{};
    Rhi::TextureHandle m_scratch{};
    // Numbers for this pass's own images, the same on every backend.
    u32 m_last_name = 0;
    u32 m_replay_output = 0;
    std::array<u32, 2> m_names{};
    int m_history_write = 0;
    RenderHistory m_history{1};
    std::optional<TaauHistoryState> m_replay_input;
};

} // namespace Luminumbra::Rendering
