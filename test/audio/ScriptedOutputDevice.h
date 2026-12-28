#pragma once

// An output device that does what a test tells it to. No sound hardware involved.

#include "audio/AudioOutput.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace Luminumbra::Client::Audio {

// What the test and the scripted device share.
struct Script {
    std::mutex mutex;
    std::optional<OutputDeviceName> present;
    OutputDeviceEvent event = OutputDeviceEvent::None;
    std::string refuse; // Non-empty: opening fails with this reason.
    bool running = true;
    int opens = 0;
    SavedAudioSettings applied;
    std::atomic<bool> open{false};
};

class ScriptedDevice final : public IAudioOutputDevice {
public:
    explicit ScriptedDevice(Script& script)
        : m_script(script) {}

    std::optional<OutputDeviceName> DefaultDevice() override {
        const std::lock_guard lock(m_script.mutex);
        return m_script.present;
    }
    OutputDeviceEvent TakeEvent() override {
        const std::lock_guard lock(m_script.mutex);
        return std::exchange(m_script.event, OutputDeviceEvent::None);
    }
    std::uint64_t BuffersRequested() const override {
        const std::lock_guard lock(m_script.mutex);
        return m_script.running ? ++m_buffers : m_buffers;
    }
    BackendOperationResult open_default_device() override {
        const std::lock_guard lock(m_script.mutex);
        if (!m_script.present)
            return {.refusal_reason = "No audio output device found"};
        if (!m_script.refuse.empty())
            return {.refusal_reason = m_script.refuse};
        ++m_script.opens;
        m_script.open = true;
        return {.ok = true,
                .device_id = m_script.present->id,
                .sample_rate = m_script.present->sample_rate};
    }
    BackendOperationResult open_device(const std::string&, std::uint32_t) override {
        return open_default_device();
    }
    BackendOperationResult reconfigure_sample_rate(std::uint32_t) override {
        const std::lock_guard lock(m_script.mutex);
        if (!m_script.present)
            return {.refusal_reason = "No audio output device found"};
        return {.ok = true,
                .device_id = m_script.present->id,
                .sample_rate = m_script.present->sample_rate};
    }
    void close_device() override {
        m_script.open = false;
    }
    bool apply_mix_settings(const SavedAudioSettings& settings) override {
        const std::lock_guard lock(m_script.mutex);
        m_script.applied = settings;
        return true;
    }
    BackendActiveSnapshot active_snapshot() const override {
        const std::lock_guard lock(m_script.mutex);
        BackendActiveSnapshot state;
        state.device_open = m_script.open;
        if (m_script.present) {
            state.device_id = m_script.present->id;
            state.sample_rate = m_script.present->sample_rate;
        }
        return state;
    }

private:
    Script& m_script;
    mutable std::uint64_t m_buffers = 0;
};

} // namespace Luminumbra::Client::Audio
