#pragma once

#include "core/RuntimeScenarioConfig.h"
#include "core/ScenarioRunner.h"

namespace Luminumbra::Client {

inline bool SessionPersistenceAllowed(bool capture_active,
                                      int exit_code,
                                      bool scenario_failed,
                                      bool content_refused,
                                      double profile_fly_seconds = 0.0) {
    // Automated flight moves the streaming anchor and camera away from the player.
    if (profile_fly_seconds > 0.0)
        return false;
    return !capture_active || (exit_code == 0 && !scenario_failed && !content_refused);
}

// The same parsed request controls startup, camera access and every save path.
struct ProfileFlight {
    bool allow_noclip;
    bool refused;
    double seconds;

    [[nodiscard]] bool SessionPersistenceAllowed(bool capture_active,
                                                 int exit_code,
                                                 bool scenario_failed,
                                                 bool content_refused) const {
        return Luminumbra::Client::SessionPersistenceAllowed(
            capture_active, exit_code, scenario_failed, content_refused, seconds);
    }
};

inline ProfileFlight
AdmitProfileFlight(ScenarioHarness::ScenarioRunnerFactory factory, int argc, char* argv[]) {
    const bool qa = factory != nullptr;
    return {qa,
            !qa && ScenarioHarness::HasCommandLineOption(argc, argv, "--profile-fly"),
            static_cast<double>(
                ScenarioHarness::GetCommandLineIntOption(argc, argv, "--profile-fly", 0))};
}

} // namespace Luminumbra::Client
