#include "EngineContracts.h"

#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

namespace Luminumbra::Contracts {

std::string_view ToString(LifecycleState state) {
    switch (state) {
        case LifecycleState::Uninitialized:
            return "uninitialized";
        case LifecycleState::Starting:
            return "starting";
        case LifecycleState::Running:
            return "running";
        case LifecycleState::Stopping:
            return "stopping";
        case LifecycleState::Stopped:
            return "stopped";
        case LifecycleState::Failed:
            return "failed";
    }
    return "unknown";
}

std::vector<SubsystemContract> KnownRuntimeSubsystemContracts() {
    return {
        {"job_system", "runtime", {}},
        {"physics_system", "game_session", {}},
        {"world_system", "game_session", {"job_system", "physics_system"}},
        {"water_system", "game_session", {"job_system", "world_system"}},
        // instinct planning runs on the fixed simulation tick after
        // the world systems exist (NeedsComponent migration landed with this
        // contract entry).
        {"instinct_system", "game_session", {"world_system"}},
        {"renderer", "client", {"world_system"}},
        {"audio", "client", {}},
        {"ui", "client", {"renderer"}},
        {"gameplay", "client", {"world_system", "physics_system", "renderer"}},
    };
}

LifecycleTracker::LifecycleTracker(std::string name)
    : m_name(std::move(name)) {}

bool LifecycleTracker::mark_starting() {
    return transition(LifecycleState::Uninitialized, LifecycleState::Starting) ||
           transition(LifecycleState::Stopped, LifecycleState::Starting);
}

bool LifecycleTracker::mark_running() {
    return transition(LifecycleState::Starting, LifecycleState::Running);
}

bool LifecycleTracker::mark_stopping() {
    return transition(LifecycleState::Running, LifecycleState::Stopping);
}

bool LifecycleTracker::mark_stopped() {
    return transition(LifecycleState::Stopping, LifecycleState::Stopped);
}

void LifecycleTracker::mark_failed(std::string reason) {
    m_state = LifecycleState::Failed;
    m_failure_reason = std::move(reason);
}

bool LifecycleTracker::transition(LifecycleState expected, LifecycleState next) {
    if (m_state != expected) {
        std::ostringstream message;
        message << m_name << " cannot transition from " << ToString(m_state) << " to "
                << ToString(next) << "; expected " << ToString(expected);
        m_failure_reason = message.str();
        return false;
    }

    m_state = next;
    m_failure_reason.clear();
    return true;
}

int PendingJobCount(const JobHandle& handle) {
    if (!handle.counter) {
        return 0;
    }
    const int pending = handle.counter->load(std::memory_order_acquire);
    return pending > 0 ? pending : 0;
}

bool IsJobComplete(const JobHandle& handle) {
    return PendingJobCount(handle) == 0;
}

OwnedJobTracker::OwnedJobTracker(std::string owner)
    : m_owner(std::move(owner)) {}

void OwnedJobTracker::track(JobHandle handle) {
    if (handle.counter || handle.completion) {
        m_handles.push_back(std::move(handle));
    }
}

void OwnedJobTracker::prune_completed() {
    m_handles.erase(std::remove_if(m_handles.begin(),
                                   m_handles.end(),
                                   [](const JobHandle& handle) { return IsJobComplete(handle); }),
                    m_handles.end());
}

void OwnedJobTracker::drain(JobSystem& job_system) {
    for (const JobHandle& handle : m_handles) {
        job_system.wait(handle);
    }
    prune_completed();
}

std::size_t OwnedJobTracker::outstanding_count() const {
    return static_cast<std::size_t>(
        std::count_if(m_handles.begin(), m_handles.end(), [](const JobHandle& handle) {
            return !IsJobComplete(handle);
        }));
}

ResourceHandle ResourceGenerationTable::create() {
    std::uint32_t slot_index = ResourceHandle::InvalidSlot;

    if (!m_free_slots.empty()) {
        slot_index = m_free_slots.back();
        m_free_slots.pop_back();
    } else {
        slot_index = static_cast<std::uint32_t>(m_slots.size());
        m_slots.push_back({});
    }

    Slot& slot = m_slots[slot_index];
    slot.active = true;
    ++m_active_count;
    return ResourceHandle{slot_index, slot.generation};
}

bool ResourceGenerationTable::destroy(ResourceHandle handle) {
    if (!is_valid(handle)) {
        return false;
    }

    Slot& slot = m_slots[handle.slot];
    slot.active = false;
    slot.generation =
        slot.generation == std::numeric_limits<std::uint32_t>::max() ? 1 : slot.generation + 1;
    m_free_slots.push_back(handle.slot);
    --m_active_count;
    return true;
}

bool ResourceGenerationTable::is_valid(ResourceHandle handle) const {
    if (!handle.valid_shape()) {
        return false;
    }
    if (handle.slot >= m_slots.size()) {
        return false;
    }

    const Slot& slot = m_slots[handle.slot];
    return slot.active && slot.generation == handle.generation;
}

} // namespace Luminumbra::Contracts
