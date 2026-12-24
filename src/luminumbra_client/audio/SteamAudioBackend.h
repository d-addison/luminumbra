#pragma once

// The only code that calls Steam Audio (#2433, #2435). Everything else sees this
// class. Built without the library, Create returns null and callers fall back.

#include "AcousticGrid.h"
#include "AcousticPaths.h"
#include "Spatializer.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::Audio {

struct SteamAudioConfig {
    std::filesystem::path hrtf; // SOFA file; must be the 48 kHz SADIE II set.
    // Traced reverb. The IR is replaced as a whole after each trace.
    int order = 3;
    float duration_s = 2.5f;
    int rays = 2048;
    int bounces = 256;
    int diffuse_samples = 1024;
};

class SteamAudioBackend {
public:
    // Control thread. Null when the library, the CPU or the filter file is unusable.
    [[nodiscard]] static std::unique_ptr<SteamAudioBackend> Create(const SteamAudioConfig& config);
    [[nodiscard]] static bool Available();
    ~SteamAudioBackend();
    SteamAudioBackend(const SteamAudioBackend&) = delete;
    SteamAudioBackend& operator=(const SteamAudioBackend&) = delete;

    // --- Audio thread: no allocation, lock or log. Outputs are overwritten. ---
    void ResetVoice(std::size_t slot) noexcept;
    // `direction` is a unit vector in listener axes: x right, y up, -z ahead.
    // `spatial` 0 keeps the sound centred, 1 applies the filters fully.
    void RenderVoice(std::size_t slot,
                     const glm::vec3& direction,
                     float spatial,
                     MonoBlock in,
                     StereoMix out) noexcept;
    // One more block of a voice that has stopped. False when nothing is left.
    bool RenderVoiceTail(std::size_t slot, StereoMix out) noexcept;
    // The listener's space. Silent until the first trace has finished.
    void RenderReverb(const ListenerPose& listener,
                      bool headphones,
                      MonoBlock in,
                      StereoMix out) noexcept;

    // --- One worker thread. ---
    void
    Trace(const AcousticGrid& grid, const AcousticSurfaces& surfaces, const glm::vec3& listener);

private:
    struct State;
    explicit SteamAudioBackend(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

} // namespace Luminumbra::Client::Audio
