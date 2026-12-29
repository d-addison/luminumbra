#pragma once

#include <cstddef>
#include <cstdint>
#include <entt/entity/registry.hpp>
#include <entt/entity/storage.hpp>

namespace luminumbra::ai {

// Reused tick-local decisions for the participants of one tick, captured before any
// movement. The rule that fills it belongs to the caller: a game derives its own
// capture and engine systems only read the result. Storage retains its pages across
// captures; lookup is constant time per participant. An entity that was never captured
// keeps its existing scheduling. This cache is neither saved nor hashed.
class TickAdmission {
public:
    // Perception, planning, flocking, steering and full lifecycle consumers
    // share this decision for both actors and the sources they can observe.
    [[nodiscard]] bool Allows(entt::entity entity) const {
        return !m_entries.contains(entity) || m_entries.get(entity).mode == Mode::Full;
    }

    [[nodiscard]] bool AllowsCoarse(entt::entity entity) const {
        return m_entries.contains(entity) && m_entries.get(entity).mode == Mode::Coarse;
    }

    void DeferNewborn(entt::entity entity) {
        m_entries.emplace(entity, Mode::Suspended, 0u);
    }

    // Uncaptured newborns and non-creature opt-ins can consume only the current tick.
    // EnTT membership includes the generation, so a reused handle cannot inherit history.
    [[nodiscard]] std::uint32_t ElapsedTicks(entt::entity entity) const {
        return m_entries.contains(entity) ? m_entries.get(entity).elapsed_ticks : 1;
    }

    // Called after this tick's consumers, before a captured owner is destroyed.
    void Forget(entt::entity entity) {
        m_entries.remove(entity);
    }

    // Const diagnostic: number of owners visited by the latest capture.
    [[nodiscard]] std::size_t owner_visits() const {
        return m_entries.size();
    }

protected:
    enum class Mode : std::uint8_t {
        Suspended,
        Full,
        Coarse
    };

    void Reset() {
        m_entries.clear();
    }

    void Admit(entt::entity entity, Mode mode, std::uint32_t elapsed_ticks) {
        m_entries.emplace(entity, mode, elapsed_ticks);
    }

private:
    struct Entry {
        Mode mode;
        std::uint32_t elapsed_ticks;
    };
    entt::storage<Entry> m_entries;
};

} // namespace luminumbra::ai
