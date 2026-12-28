#pragma once

#include "audio/AudioDeviceRecovery.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace Luminumbra::Client::Audio {

enum class OutputDeviceEvent : std::uint8_t {
    None = 0,
    Lost,    // The stream stopped and will not continue by itself.
    Rerouted // The stream continues on another device or at another rate.
};

struct OutputDeviceName {
    std::string id;
    std::uint32_t sample_rate = 0;
};

// An output device as AudioOutput's worker sees it. Only that worker calls it.
class IAudioOutputDevice : public IAudioDeviceBackend {
public:
    // The device a new stream would use now; empty when there is none.
    [[nodiscard]] virtual std::optional<OutputDeviceName> DefaultDevice() = 0;
    // Clears the event it returns. Must not block.
    [[nodiscard]] virtual OutputDeviceEvent TakeEvent() = 0;
    // Grows with every buffer the open device asked for.
    [[nodiscard]] virtual std::uint64_t BuffersRequested() const = 0;
};

struct AudioOutputTimings {
    std::chrono::milliseconds tick{10};
    std::chrono::milliseconds first_retry{500};
    std::chrono::milliseconds longest_retry{4000};
    // An open device that asks for nothing this long counts as lost.
    std::chrono::milliseconds stalled{2000};
};

// Keeps one output device open from a worker thread, reopens it after loss and
// says truthfully what is playing. While no device is open the worker itself
// pulls the mix at normal speed and drops it, so sounds still start, age and end:
// a device that comes back joins the present, never a queue of old sounds.
class AudioOutput {
public:
    // Fills `frames` interleaved stereo frames. Called by the device or by the
    // worker, never by both at once.
    using Render = std::function<void(float* output, std::uint32_t frames)>;

    AudioOutput(std::unique_ptr<IAudioOutputDevice> device,
                Render silent_clock,
                const SavedAudioSettings& settings,
                AudioOutputTimings timings = {});
    // Returns once no thread can call the renderer any more.
    ~AudioOutput();
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;

    // Waits for the first open attempt, whatever its result. False on timeout.
    bool WaitForFirstAttempt(std::chrono::milliseconds limit);

    // Never blocks on a device.
    void ApplySettings(const SavedAudioSettings& settings);
    [[nodiscard]] EffectiveAudioState State() const;

private:
    using Clock = std::chrono::steady_clock;
    void Run();
    void Publish();
    void RenderSilently(Clock::time_point now);

    std::unique_ptr<IAudioOutputDevice> m_device;
    Render m_render;
    AudioOutputTimings m_timings;

    mutable std::mutex m_mutex; // Guards the members up to the worker's own.
    std::condition_variable m_wake;
    bool m_stop = false;
    bool m_attempted = false;
    std::optional<SavedAudioSettings> m_pending;
    EffectiveAudioState m_published;

    // Worker only.
    AudioDeviceRecoveryController m_controller;
    SavedAudioSettings m_initial;
    std::vector<float> m_discard;
    Clock::time_point m_silent_since{};
    std::uint64_t m_silent_frames = 0;

    std::thread m_worker; // Last: starts when everything above exists.
};

} // namespace Luminumbra::Client::Audio
