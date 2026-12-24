#include "audio/MiniaudioOutputDevice.h"

#include "audio/Spatializer.h"

#include <array>
#include <atomic>
#include <vector>

namespace Luminumbra::Client::Audio {
namespace {
constexpr std::array kRealBackends{ma_backend_wasapi,
                                   ma_backend_dsound,
                                   ma_backend_winmm,
                                   ma_backend_coreaudio,
                                   ma_backend_sndio,
                                   ma_backend_audio4,
                                   ma_backend_oss,
                                   ma_backend_pulseaudio,
                                   ma_backend_alsa,
                                   ma_backend_jack,
                                   ma_backend_aaudio,
                                   ma_backend_opensl,
                                   ma_backend_webaudio};
} // namespace

struct MiniaudioOutputDevice::State {
    RenderFn render = nullptr;
    void* user = nullptr;
    std::vector<ma_backend> backends;

    ma_context context{};
    bool context_ready = false;
    ma_device device{};
    bool open = false;
    SavedAudioSettings settings{};

    // Written by miniaudio's threads.
    std::atomic<bool> lost{false};
    std::atomic<bool> rerouted{false};
    std::atomic<std::uint64_t> buffers{0};

    bool OpenContext() {
        if (!context_ready)
            context_ready = ma_context_init(backends.data(),
                                            static_cast<ma_uint32>(backends.size()),
                                            nullptr,
                                            &context) == MA_SUCCESS;
        return context_ready;
    }

    // The next attempt then chooses a backend again, for example once the
    // desktop's sound server is running.
    void CloseContext() {
        if (context_ready)
            ma_context_uninit(&context);
        context_ready = false;
    }

    // Null when `name` is empty and there is no default.
    const ma_device_info* Find(std::string_view name) {
        ma_device_info* found = nullptr;
        ma_uint32 count = 0;
        if (!OpenContext() ||
            ma_context_get_devices(&context, &found, &count, nullptr, nullptr) != MA_SUCCESS ||
            !found)
            return nullptr;
        const ma_device_info* fallback = nullptr;
        for (ma_uint32 i = 0; i < count; ++i) {
            if (!name.empty() && name == found[i].name)
                return &found[i];
            if (name.empty() && found[i].isDefault)
                return &found[i];
            if (!fallback)
                fallback = &found[i];
        }
        return name.empty() ? fallback : nullptr;
    }

    std::string Name() {
        std::array<char, MA_MAX_DEVICE_NAME_LENGTH + 1> name{};
        if (ma_device_get_name(
                &device, ma_device_type_playback, name.data(), name.size(), nullptr) !=
                MA_SUCCESS ||
            name[0] == '\0')
            return "Default output";
        return name.data();
    }

    // A null id follows the system's default device when that changes.
    BackendOperationResult Open(const ma_device_id* id) {
        auto config = ma_device_config_init(ma_device_type_playback);
        config.playback.pDeviceID = id;
        config.playback.format = ma_format_f32;
        config.playback.channels = 2;
        config.sampleRate = kMixSampleRate;
        config.periodSizeInFrames = kMixBlockFrames;
        config.pUserData = this;
        config.dataCallback = [](ma_device* from, void* output, const void*, ma_uint32 frames) {
            auto& state = *static_cast<State*>(from->pUserData);
            state.render(state.user, static_cast<float*>(output), frames);
            state.buffers.fetch_add(1, std::memory_order_relaxed);
        };
        config.notificationCallback = [](const ma_device_notification* notification) {
            auto& state = *static_cast<State*>(notification->pDevice->pUserData);
            if (notification->type == ma_device_notification_type_stopped)
                state.lost.store(true, std::memory_order_release);
            else if (notification->type == ma_device_notification_type_rerouted)
                state.rerouted.store(true, std::memory_order_release);
        };
        lost = false;
        rerouted = false;
        if (const auto result = ma_device_init(&context, &config, &device); result != MA_SUCCESS)
            return {.refusal_reason = std::string("Audio device could not be opened: ") +
                                      ma_result_description(result)};
        if (const auto result = ma_device_start(&device); result != MA_SUCCESS) {
            ma_device_uninit(&device);
            return {.refusal_reason = std::string("Audio device could not be started: ") +
                                      ma_result_description(result)};
        }
        open = true;
        return {.ok = true, .device_id = Name(), .sample_rate = device.playback.internalSampleRate};
    }

    void Close() {
        if (!open)
            return;
        ma_device_uninit(&device); // Joins the callback thread.
        open = false;
        lost = false; // Our own stop is not a loss.
        rerouted = false;
    }
};

MiniaudioOutputDevice::MiniaudioOutputDevice(RenderFn render,
                                             void* user,
                                             std::span<const ma_backend> backends)
    : m_state(std::make_unique<State>()) {
    m_state->render = render;
    m_state->user = user;
    if (backends.empty())
        backends = kRealBackends;
    m_state->backends.assign(backends.begin(), backends.end());
}

MiniaudioOutputDevice::~MiniaudioOutputDevice() {
    m_state->Close();
    m_state->CloseContext();
}

std::optional<OutputDeviceName> MiniaudioOutputDevice::DefaultDevice() {
    if (const auto* info = m_state->Find({}))
        return OutputDeviceName{info->name, kMixSampleRate};
    if (!m_state->open)
        m_state->CloseContext();
    return std::nullopt;
}

OutputDeviceEvent MiniaudioOutputDevice::TakeEvent() {
    if (m_state->lost.exchange(false, std::memory_order_acquire))
        return OutputDeviceEvent::Lost;
    if (m_state->rerouted.exchange(false, std::memory_order_acquire))
        return OutputDeviceEvent::Rerouted;
    return OutputDeviceEvent::None;
}

std::uint64_t MiniaudioOutputDevice::BuffersRequested() const {
    return m_state->buffers.load(std::memory_order_relaxed);
}

BackendOperationResult MiniaudioOutputDevice::open_default_device() {
    close_device();
    if (!DefaultDevice())
        return {.refusal_reason = "No audio output device found"};
    return m_state->Open(nullptr);
}

BackendOperationResult MiniaudioOutputDevice::open_device(const std::string& device_id,
                                                          std::uint32_t) {
    close_device();
    const auto* found = m_state->Find(device_id);
    if (!found)
        return {.refusal_reason = "Audio device not found: " + device_id};
    const ma_device_id id = found->id;
    return m_state->Open(found->isDefault ? nullptr : &id);
}

// The stream itself always runs at 48 kHz, so there is nothing to reopen; this
// reports where the stream now runs.
BackendOperationResult MiniaudioOutputDevice::reconfigure_sample_rate(std::uint32_t) {
    if (!m_state->open)
        return {.refusal_reason = "No audio output device is open"};
    return {.ok = true,
            .device_id = m_state->Name(),
            .sample_rate = m_state->device.playback.internalSampleRate};
}

void MiniaudioOutputDevice::close_device() {
    m_state->Close();
}

// The mix applies its own levels; this keeps what it was told, for reporting.
bool MiniaudioOutputDevice::apply_mix_settings(const SavedAudioSettings& settings) {
    m_state->settings = settings;
    return true;
}

BackendActiveSnapshot MiniaudioOutputDevice::active_snapshot() const {
    if (!m_state->open)
        return {};
    return {.device_open = true,
            .device_id = m_state->Name(),
            .sample_rate = m_state->device.playback.internalSampleRate,
            .applied_master = m_state->settings.master,
            .applied_music = m_state->settings.music,
            .applied_sfx = m_state->settings.sfx,
            .applied_ambient = m_state->settings.ambient,
            .applied_spatial_mode = m_state->settings.spatial_mode};
}

} // namespace Luminumbra::Client::Audio
