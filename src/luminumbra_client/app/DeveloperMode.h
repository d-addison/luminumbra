#pragma once

// Developer mode: a run the person started on purpose with --developer. Tools that break the
// rules of play (free flight through walls) are for that run only. This is not the same as
// DeveloperUiPolicy, which only says whether the developer panels may be drawn.

#include <atomic>
#include <string_view>

namespace Luminumbra::Client::App {

namespace detail {
inline std::atomic<bool>& DeveloperModeFlag() noexcept {
    static std::atomic<bool> declared{false};
    return declared;
}
inline std::atomic<bool>& ProfileFlightFlag() noexcept {
    static std::atomic<bool> declared{false};
    return declared;
}
} // namespace detail

// Set once at start-up from the command line.
inline void DeclareDeveloperMode(bool on) noexcept {
    detail::DeveloperModeFlag().store(on, std::memory_order_relaxed);
}
[[nodiscard]] inline bool DeveloperModeDeclared() noexcept {
    return detail::DeveloperModeFlag().load(std::memory_order_relaxed);
}

// Whether the local player may leave the body and fly. A session that has its own rule (a
// joined game) does not ask this; its rule stands as it is.
[[nodiscard]] inline bool LocalNoclipPermitted() noexcept {
    return DeveloperModeDeclared();
}

// A scripted profiling run (--profile-fly N) moves the camera along its own path. It needs the
// detach but not the player's free-flight controls, so it has its own declaration and does not
// open ToggleNoclip, the console command or the pad.
inline void DeclareProfileFlight(bool on) noexcept {
    detail::ProfileFlightFlag().store(on, std::memory_order_relaxed);
}
[[nodiscard]] inline bool ProfileFlightDeclared() noexcept {
    return detail::ProfileFlightFlag().load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool LocalProfileFlightPermitted() noexcept {
    return ProfileFlightDeclared() || LocalNoclipPermitted();
}

inline constexpr std::string_view kNoclipNeedsDeveloperMode =
    "Free flight is for developer mode only. Start the game with --developer to use it.";

// For tests: declares developer mode for one scope and restores what was there.
class ScopedDeveloperMode {
public:
    explicit ScopedDeveloperMode(bool on = true) noexcept
        : m_before(DeveloperModeDeclared()) {
        DeclareDeveloperMode(on);
    }
    ~ScopedDeveloperMode() {
        DeclareDeveloperMode(m_before);
    }
    ScopedDeveloperMode(const ScopedDeveloperMode&) = delete;
    ScopedDeveloperMode& operator=(const ScopedDeveloperMode&) = delete;

private:
    bool m_before;
};

// For tests: declares a profiling flight for one scope and restores what was there.
class ScopedProfileFlight {
public:
    explicit ScopedProfileFlight(bool on = true) noexcept
        : m_before(ProfileFlightDeclared()) {
        DeclareProfileFlight(on);
    }
    ~ScopedProfileFlight() {
        DeclareProfileFlight(m_before);
    }
    ScopedProfileFlight(const ScopedProfileFlight&) = delete;
    ScopedProfileFlight& operator=(const ScopedProfileFlight&) = delete;

private:
    bool m_before;
};

} // namespace Luminumbra::Client::App
