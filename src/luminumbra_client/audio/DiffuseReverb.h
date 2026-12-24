#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace Luminumbra::Client::Audio {

struct DiffuseReverbParams {
    float wet = 0.0f;
    float dry = 1.0f;
    // Crossfade the send between immediate and 25 ms pre-delay.
    float size = 0.5f;
    // Shortens the high-band time by up to 75%.
    float damping = 0.0f;
    // Seconds below 800 Hz, between 800 Hz and 8 kHz, and above 8 kHz.
    std::array<float, 3> rt60{1.0f, 1.0f, 1.0f};
    bool bypass = false;
};

// Stages process complete interleaved stereo frames in place. Prepare storage
// (including any future impulse response) before attaching to the graph.
class ReverbStage {
public:
    virtual ~ReverbStage() = default;
    virtual void process(std::span<float> stereo) noexcept = 0;
};

class DiffuseReverb final : public ReverbStage {
public:
    // The optional downstream stage must outlive this instance.
    explicit DiffuseReverb(std::uint32_t sampleRate,
                           DiffuseReverbParams initial = {},
                           ReverbStage* downstream = nullptr);
    ~DiffuseReverb() override;

    // One control thread publishes snapshots. One audio thread renders.
    void set_parameters(DiffuseReverbParams params) noexcept;
    void process(std::span<float> stereo) noexcept override;

private:
    struct DiffuseReverbState;
    std::unique_ptr<DiffuseReverbState> m_state;
};

} // namespace Luminumbra::Client::Audio
