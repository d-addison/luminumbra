#pragma once

// The seam between the sound mixer and whatever places a sound in space.
//
// The mixer owns voices, buses, gains and fades. A spatializer turns one mono
// voice into stereo and may add shared output such as a reverb tail. HRTF,
// occlusion and reverb live behind this interface; the mixer never sees them.
// Samples arrive with distance gain applied. Muffling by air or by obstacles
// belongs to the spatializer; Doppler is the mixer's. Interface sounds and music
// never come here.
//
// Two threads call it:
//   control thread  Prepare, UpdateScene. May allocate, lock and trace rays.
//   audio thread    BeginBlock, StartVoice, RenderVoice, EndBlock. Must not
//                   allocate, lock, log, wait or touch files.
// UpdateScene can run while the audio thread renders, so an implementation
// hands its results over without locks. Prepare never overlaps either.

#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Luminumbra::Client::Audio {

inline constexpr std::uint32_t kMixSampleRate = 48'000;
// Every spatializer call covers exactly this many frames, whatever the device asks for.
inline constexpr std::size_t kMixBlockFrames = 480;
inline constexpr std::size_t kMaxRenderedVoices = 64;
inline constexpr std::size_t kMaxSoundSources = 1'024;

// World axes, metres. forward and up are unit length and not parallel.
struct ListenerPose {
    glm::vec3 position{0.0f};
    glm::vec3 forward{0.0f, 0.0f, -1.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
};

struct SpatialSceneSource {
    std::uint64_t sound = 0; // Same value as SpatialVoice::sound; never reused.
    glm::vec3 position{0.0f};
    float radius_m = 0.0f; // Size of the emitter, for soft occlusion.
};

struct SpatialBlock {
    ListenerPose listener{};
    bool headphones = true; // False asks for loudspeaker output (no HRTF).
};

struct SpatialVoice {
    std::uint64_t sound = 0;
    std::size_t slot = 0; // [0, kMaxRenderedVoices). Stable while the voice is rendered.
    glm::vec3 position{0.0f};
    float radius_m = 0.0f;
    // Extra gain for the reverb send. The samples already carry every other gain,
    // including distance, bus, duck and fade, so a muted bus also mutes its reverb.
    // It compensates distance gain up to 4x, so reverb falls more slowly with
    // distance than the direct sound.
    float reverb_send = 1.0f;
};

using MonoBlock = std::span<const float, kMixBlockFrames>;

struct StereoMix {
    std::span<float, kMixBlockFrames> left;
    std::span<float, kMixBlockFrames> right;
};

class ISpatializer {
public:
    ISpatializer() = default;
    virtual ~ISpatializer() = default;
    ISpatializer(const ISpatializer&) = delete;
    ISpatializer& operator=(const ISpatializer&) = delete;

    // Control thread, before the first block. Allocate everything here. False means
    // the mixer keeps the pan-only spatializer.
    [[nodiscard]] virtual bool Prepare() = 0;

    // Control thread, once per game update. `sources` holds the sounds that may be
    // rendered soon, most audible first. The span is valid only during the call.
    // Every sound that something could hide is listed in at least one update before its first
    // RenderVoice. One that is never listed surrounds the listener: render it without
    // occlusion.
    virtual void UpdateScene(const ListenerPose& listener,
                             std::span<const SpatialSceneSource> sources) {
        (void)listener;
        (void)sources;
    }

    // Audio thread, first call of each block.
    virtual void BeginBlock(const SpatialBlock& block) noexcept = 0;
    // The slot now belongs to another sound: drop its filter history and tail.
    virtual void StartVoice(std::size_t slot) noexcept = 0;
    // Add the voice to `mix`. Do not overwrite: other voices are already in it.
    virtual void
    RenderVoice(const SpatialVoice& voice, MonoBlock samples, StereoMix mix) noexcept = 0;
    // Last call of each block, also when no voice was rendered, so tails ring out.
    virtual void EndBlock(StereoMix mix) noexcept {
        (void)mix;
    }

    // True when SpatialBlock::headphones changes the output. Settings offer the
    // headphone choice only then.
    [[nodiscard]] virtual bool HasHeadphoneMode() const noexcept {
        return false;
    }
};

// Equal-power left/right panning. No HRTF, occlusion or reverb.
class PanSpatializer final : public ISpatializer {
public:
    [[nodiscard]] bool Prepare() override {
        started_.fill(false);
        return true;
    }

    void BeginBlock(const SpatialBlock& block) noexcept override {
        listener_ = block.listener;
        const glm::vec3 right = glm::cross(listener_.forward, listener_.up);
        const float length = glm::length(right);
        right_ = length > 1e-6f ? right / length : glm::vec3(1.0f, 0.0f, 0.0f);
    }

    void StartVoice(std::size_t slot) noexcept override {
        if (slot < started_.size())
            started_[slot] = false;
    }

    void
    RenderVoice(const SpatialVoice& voice, MonoBlock samples, StereoMix mix) noexcept override {
        if (voice.slot >= gains_.size())
            return;
        const Gains target = Pan(voice.position, voice.radius_m);
        Gains& current = gains_[voice.slot];
        if (!started_[voice.slot]) {
            current = target;
            started_[voice.slot] = true;
        }
        // Ramp across the block so a moving sound or a turning head does not click.
        const float step = 1.0f / static_cast<float>(kMixBlockFrames);
        for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
            const float t = static_cast<float>(i + 1) * step;
            mix.left[i] += samples[i] * (current.left + (target.left - current.left) * t);
            mix.right[i] += samples[i] * (current.right + (target.right - current.right) * t);
        }
        current = target;
    }

private:
    struct Gains {
        float left = 0.0f;
        float right = 0.0f;
    };

    [[nodiscard]] Gains Pan(const glm::vec3& position, float radius) const noexcept {
        const glm::vec3 offset = position - listener_.position;
        const float distance = glm::length(offset);
        // Inside the emitter, or closer than half a metre, a sound has no clear side.
        const float reach = std::max(distance, std::max(radius, 0.5f));
        const float side = std::clamp(glm::dot(offset, right_) / reach, -1.0f, 1.0f);
        const float angle = (side + 1.0f) * 0.78539816339744830962f;
        return {std::cos(angle), std::sin(angle)};
    }

    ListenerPose listener_{};
    glm::vec3 right_{1.0f, 0.0f, 0.0f};
    std::array<Gains, kMaxRenderedVoices> gains_{};
    std::array<bool, kMaxRenderedVoices> started_{};
};

} // namespace Luminumbra::Client::Audio
