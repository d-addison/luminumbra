#pragma once

#include "audio/AudioOutput.h"

#include <memory>
#include <span>

#include <miniaudio.h>

namespace Luminumbra::Client::Audio {

// Opens a 48 kHz stereo stream of 480-frame periods; miniaudio converts to
// whatever the hardware runs at. The callback thread touches atomics and the
// renderer only.
class MiniaudioOutputDevice final : public IAudioOutputDevice {
public:
    using RenderFn = void (*)(void* user, float* output, ma_uint32 frames);

    // An empty list means every real backend. miniaudio's null backend is never
    // chosen by itself: it would report working sound on a machine with none.
    MiniaudioOutputDevice(RenderFn render, void* user, std::span<const ma_backend> backends = {});
    ~MiniaudioOutputDevice() override;

    std::optional<OutputDeviceName> DefaultDevice() override;
    OutputDeviceEvent TakeEvent() override;
    std::uint64_t BuffersRequested() const override;

    BackendOperationResult open_default_device() override;
    BackendOperationResult open_device(const std::string& device_id,
                                       std::uint32_t sample_rate) override;
    BackendOperationResult reconfigure_sample_rate(std::uint32_t new_sample_rate) override;
    void close_device() override;
    bool apply_mix_settings(const SavedAudioSettings& settings) override;
    BackendActiveSnapshot active_snapshot() const override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace Luminumbra::Client::Audio
