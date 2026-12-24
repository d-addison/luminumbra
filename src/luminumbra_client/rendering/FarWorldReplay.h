#pragma once

#include "RenderHistory.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
enum class ReplayObjectKind {
    VertexArray,
    Framebuffer,
    LayerFramebuffer,
    Program
};
// First-mutation journal shared by production and fake accessors. A second
// cascade must not replace the pre-replay snapshot with partially replayed state.
template<class State>
class ReplayObjectJournal {
public:
    template<class Read>
    void Preserve(std::uint32_t name, Read read) {
        for (const auto& entry : entries_)
            if (entry.first == name)
                return;
        entries_.emplace_back(name, read());
    }
    template<class Write>
    void Restore(Write write) noexcept {
        static_assert(std::is_nothrow_invocable_v<Write&, std::uint32_t, const State&>);
        for (const auto& entry : entries_)
            write(entry.first, entry.second);
        entries_.clear();
    }

private:
    std::vector<std::pair<std::uint32_t, State>> entries_;
};
// GL-free seam: production captures all touched GL state; tests implement it
// with plain values. Restoration must not throw, including during unwinding.
class ReplayStateAccess {
public:
    virtual ~ReplayStateAccess() = default;
    virtual void Save() = 0;
    virtual void Restore() noexcept = 0;
    virtual void PreserveObject(ReplayObjectKind kind, std::uint32_t name) = 0;
};
inline ReplayStateAccess*& active_replay_state() {
    static thread_local ReplayStateAccess* state = nullptr;
    return state;
}
inline void PreserveReplayObject(ReplayObjectKind kind, std::uint32_t name) {
    if (active_replay_state())
        active_replay_state()->PreserveObject(kind, name);
}
class ReplayStateGuard {
public:
    explicit ReplayStateGuard(ReplayStateAccess& access)
        : access_(access) {
        access_.Save();
        previous_ = std::exchange(active_replay_state(), &access_);
    }
    ~ReplayStateGuard() {
        active_replay_state() = previous_;
        access_.Restore();
    }
    ReplayStateGuard(const ReplayStateGuard&) = delete;
    ReplayStateGuard& operator=(const ReplayStateGuard&) = delete;

private:
    ReplayStateAccess& access_;
    ReplayStateAccess* previous_ = nullptr;
};
template<class Restore>
class ReplayRollback {
public:
    explicit ReplayRollback(Restore restore)
        : restore_(std::move(restore)) {
        static_assert(std::is_nothrow_invocable_v<Restore&>);
    }
    ~ReplayRollback() {
        restore_();
    }
    ReplayRollback(const ReplayRollback&) = delete;
    ReplayRollback& operator=(const ReplayRollback&) = delete;

private:
    Restore restore_;
};
// Save completes before any mutation. Both guards cover begin AND dispatch,
// and the ON CPU state is restored before entry device state on either exit.
template<class Save, class Begin, class Run>
void RunFarWorldReplay(ReplayStateAccess& access, Save save, Begin begin, Run run) {
    auto restore = save();
    ReplayStateGuard bindings(access);
    ReplayRollback<decltype(restore)> rollback(std::move(restore));
    begin();
    run();
}

struct FarReplayCamera {
    std::array<float, 16> view{}, projection{};
    float zoom = 0, near_plane = 0, far_plane = 0;
    std::uint32_t width = 0, height = 0, internal_width = 0, internal_height = 0;
    std::uint32_t target = 0, target_width = 0, target_height = 0;
    bool offscreen = false;
};
enum class FarReplayRefusal {
    None,
    NotStarted,
    Unprepared,
    AlreadyReplaying,
    ViewChanged,
    ProjectionChanged,
    DimensionsChanged,
    TaauHistoryChanged
};
inline FarReplayRefusal CheckFarReplay(bool started,
                                       bool prepared,
                                       bool replaying,
                                       const FarReplayCamera& on,
                                       const FarReplayCamera& now,
                                       bool history_matches = true) noexcept {
    if (!started)
        return FarReplayRefusal::NotStarted;
    if (!prepared)
        return FarReplayRefusal::Unprepared;
    if (replaying)
        return FarReplayRefusal::AlreadyReplaying;
    if (on.view != now.view)
        return FarReplayRefusal::ViewChanged;
    if (on.width != now.width || on.height != now.height ||
        on.internal_width != now.internal_width || on.internal_height != now.internal_height ||
        on.target != now.target || on.target_width != now.target_width ||
        on.target_height != now.target_height || on.offscreen != now.offscreen)
        return FarReplayRefusal::DimensionsChanged;
    if (on.projection != now.projection || on.zoom != now.zoom || on.near_plane != now.near_plane ||
        on.far_plane != now.far_plane)
        return FarReplayRefusal::ProjectionChanged;
    if (!history_matches)
        return FarReplayRefusal::TaauHistoryChanged;
    return FarReplayRefusal::None;
}
// A replay must use the exact pair read by the original resolve. The pending
// key distinguishes resets and bank reuse even when texture names survive.
struct TaauHistoryState {
    std::array<std::uint32_t, 2> textures{};
    int write_index = 0;
    std::optional<HistoryKey> color;
    std::optional<HistoryKey> depth;
    HistoryKey pending{};

    bool valid() const {
        return color && color == depth;
    }
    bool operator==(const TaauHistoryState&) const = default;
};
struct TaauResolvePlan {
    std::uint32_t read_texture = 0, output_texture = 0;
    bool history_valid = false, commit_history = false;
};
inline TaauResolvePlan
PlanTaauResolve(const TaauHistoryState& input, std::uint32_t scratch, bool replay) noexcept {
    if (input.write_index != 0 && input.write_index != 1)
        return {};
    return {input.valid() ? input.textures[static_cast<std::size_t>(1 - input.write_index)] : 0u,
            replay ? scratch : input.textures[static_cast<std::size_t>(input.write_index)],
            input.valid(),
            !replay};
}
struct FarReplayEffects {
    bool replay = false;
    bool Timers() const noexcept {
        return !replay;
    }
    bool ExposureReadback() const noexcept {
        return !replay;
    }
    bool Evidence() const noexcept {
        return !replay;
    }
};
} // namespace Luminumbra::Rendering
