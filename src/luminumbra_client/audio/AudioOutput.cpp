#include "audio/AudioOutput.h"

#include "audio/Spatializer.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Client::Audio {

AudioOutput::AudioOutput(std::unique_ptr<IAudioOutputDevice> device,
                         Render silent_clock,
                         const SavedAudioSettings& settings,
                         AudioOutputTimings timings)
    : m_device(std::move(device))
    , m_render(std::move(silent_clock))
    , m_timings(timings)
    , m_controller(m_device.get())
    , m_initial(settings)
    , m_discard(static_cast<std::size_t>(kMixBlockFrames) * 2)
    , m_worker([this] { Run(); }) {}

AudioOutput::~AudioOutput() {
    {
        const std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_worker.join();
}

bool AudioOutput::WaitForFirstAttempt(std::chrono::milliseconds limit) {
    std::unique_lock lock(m_mutex);
    return m_wake.wait_for(lock, limit, [this] { return m_attempted; });
}

void AudioOutput::ApplySettings(const SavedAudioSettings& settings) {
    const std::lock_guard lock(m_mutex);
    m_pending = settings;
}

EffectiveAudioState AudioOutput::State() const {
    const std::lock_guard lock(m_mutex);
    return m_published;
}

void AudioOutput::Publish() {
    const std::lock_guard lock(m_mutex);
    m_published = m_controller.effective_state();
}

void AudioOutput::RenderSilently(Clock::time_point now) {
    const auto elapsed = std::chrono::duration<double>(now - m_silent_since).count();
    const auto due = static_cast<std::uint64_t>(std::max(elapsed, 0.0) * kMixSampleRate);
    // After a long stall (debugger, sleep) continue from now instead of catching up.
    if (due > m_silent_frames + kMixSampleRate) {
        m_silent_since = now;
        m_silent_frames = 0;
        return;
    }
    while (m_silent_frames + kMixBlockFrames <= due) {
        m_render(m_discard.data(), kMixBlockFrames);
        m_silent_frames += kMixBlockFrames;
    }
}

void AudioOutput::Run() {
    m_controller.start(m_initial);
    Publish();
    {
        const std::lock_guard lock(m_mutex);
        m_attempted = true;
    }
    m_wake.notify_all();

    auto now = Clock::now();
    auto retry = m_timings.first_retry;
    auto next_attempt = now + retry;
    auto last_buffer = now;
    std::uint64_t buffers = m_device ? m_device->BuffersRequested() : 0;
    m_silent_since = now;

    const auto lose = [&](std::string_view reason) {
        m_controller.on_device_lost(reason);
        now = Clock::now();
        retry = m_timings.first_retry;
        // Another device is usually there already, so the first try is immediate.
        next_attempt = now;
        m_silent_since = now;
        m_silent_frames = 0;
    };

    std::unique_lock lock(m_mutex);
    while (!m_wake.wait_for(lock, m_timings.tick, [this] { return m_stop; })) {
        const auto settings = std::exchange(m_pending, std::nullopt);
        lock.unlock();

        now = Clock::now();
        const bool was_active = m_controller.effective_state().output_active;
        if (settings)
            m_controller.apply_settings(*settings);

        if (was_active && !m_controller.effective_state().output_active) {
            const std::string reason = m_controller.effective_state().refusal_reason;
            lose(reason);
        } else if (was_active) {
            const auto requested = m_device->BuffersRequested();
            if (requested != buffers) {
                buffers = requested;
                last_buffer = now;
            }
            const auto event = m_device->TakeEvent();
            if (event == OutputDeviceEvent::Lost) {
                lose("Audio device disconnected");
            } else if (event == OutputDeviceEvent::Rerouted) {
                const auto current = m_device->active_snapshot();
                m_controller.on_sample_rate_changed(current.sample_rate);
                last_buffer = now;
            } else if (now - last_buffer > m_timings.stalled) {
                lose("Audio device stopped responding");
            }
        } else if (m_device && now >= next_attempt) {
            const auto found = m_device->DefaultDevice();
            const bool open =
                found && m_controller.on_device_hotplugged(found->id, found->sample_rate);
            now = Clock::now();
            if (open) {
                (void)m_device->TakeEvent(); // Anything older belongs to the last stream.
                buffers = m_device->BuffersRequested();
                last_buffer = now;
            } else {
                next_attempt = now + retry;
                retry = std::min(retry * 2, m_timings.longest_retry);
            }
        }
        if (!m_controller.effective_state().output_active)
            RenderSilently(now);
        Publish();
        lock.lock();
    }
    lock.unlock();
    if (m_device)
        m_device->close_device();
}

} // namespace Luminumbra::Client::Audio
