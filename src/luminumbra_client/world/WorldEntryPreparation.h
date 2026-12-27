#pragma once

#include "../app/ActiveSession.h"
#include "WorldEntry.h"

#include <chrono>
#include <exception>
#include <future>
#include <string>
#include <utility>

namespace Luminumbra::Client {

// Surface admission and settling wait on the job pool, even with a single worker.
// Give the session to a separate thread until those barriers finish. Frame readers
// (including diagnostics) see an empty ActiveSession until the owner is returned.
class WorldEntryPreparation {
public:
    explicit WorldEntryPreparation(ActiveSession& active)
        : m_active(active) {}

    ~WorldEntryPreparation() {
        if (busy())
            finish();
    }

    bool busy() const {
        return m_result.valid();
    }

    // True while a session exists on the frame thread or parked on the worker.
    // Session-scoped caches use this so background preparation does not drop them.
    bool session_present() const {
        return static_cast<bool>(m_active) || busy();
    }

    std::string failure_message() const {
        if (m_failure) {
            try {
                std::rethrow_exception(m_failure);
            } catch (const std::exception& error) {
                return error.what();
            } catch (...) {
                return "World preparation failed.";
            }
        }
        return "Surface preparation exceeds the supported work budget.";
    }

    template<typename Prepare>
    WorldEntryResult advance(Prepare&& prepare) {
        if (busy())
            return poll();
        m_failure = nullptr;
        if (!m_active || m_active.visiting())
            return WorldEntryResult::Failed;
        m_preparing = std::move(m_active);
        try {
            m_result = std::async(
                std::launch::async,
                [session = m_preparing.get(), work = std::forward<Prepare>(prepare)]() mutable {
                    return work(*session);
                });
        } catch (...) {
            m_failure = std::current_exception();
            m_active = std::move(m_preparing);
            return WorldEntryResult::Failed;
        }
        return WorldEntryResult::Pending;
    }

    WorldEntryResult poll() {
        if (!busy())
            return WorldEntryResult::Failed;
        if (m_result.wait_for(std::chrono::seconds::zero()) != std::future_status::ready)
            return WorldEntryResult::Pending;
        return finish();
    }

    // Only shutdown may wait. Normal loading and cancellation poll once per frame.
    WorldEntryResult finish() {
        if (!busy())
            return WorldEntryResult::Failed;
        bool prepared = false;
        try {
            prepared = m_result.get();
        } catch (...) {
            m_failure = std::current_exception();
        }
        m_active = std::move(m_preparing);
        return prepared ? WorldEntryResult::Complete : WorldEntryResult::Failed;
    }

private:
    ActiveSession& m_active;
    ActiveSession m_preparing;
    std::future<bool> m_result;
    std::exception_ptr m_failure;
};

} // namespace Luminumbra::Client
