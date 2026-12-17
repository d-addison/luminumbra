#pragma once

#include "app/RegisterDeveloperWidgets.h"
#include "luminumbra_common/replay/BodyTrace.h"

namespace Luminumbra::Client::App {

// Owned by the player.state service. Closing or restarting this independent
// course cannot send commands to the local body host or the world session.
class BodyTuning {
public:
    using Preset = luminumbra::body::BipedPreset;
    [[nodiscard]] DeveloperWidgetService Widget(Debug::AvailabilityFn available,
                                                Debug::DrawFn player);
    void Start(Preset preset, std::uint32_t seed, bool record);
    void Stop();
    bool Stage(std::uint64_t tick, Replay::BodyTraceEdit edit);
    bool RequestThirdPerson();
    bool Step(const luminumbra::body::BodyIntentV1& command);
    bool ReplayRecording(Preset preset);
    [[nodiscard]] std::string Inspect() const;
    [[nodiscard]] const Replay::BodyTracePlayer* session() const {
        return session_.get();
    }

private:
    void Draw();
    std::unique_ptr<Replay::BodyTracePlayer> session_;
    std::string message_;
    std::string recording_;
    int preset_ = 0;
    int duration_ = 6;
    int turn_ = 30000;
    int lead_ = 1;
    int forward_ = 32767;
    int yaw_ = 0;
    bool sprint_ = false;
    bool record_ = true;
    bool playback_ = false;
    std::uint32_t sequence_ = 0;
};
} // namespace Luminumbra::Client::App
