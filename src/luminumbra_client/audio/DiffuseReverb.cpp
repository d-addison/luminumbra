#include "DiffuseReverb.h"
#include <steam-audio/reverb_effect.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <vector>

namespace Luminumbra::Client::Audio {
namespace {
constexpr unsigned kPending = 4u;
static_assert(std::atomic<unsigned>::is_always_lock_free);

float Unit(float x) noexcept {
    return std::isfinite(x) ? std::clamp(x, 0.0f, 1.0f) : 0.0f;
}

DiffuseReverbParams Sanitize(DiffuseReverbParams p) noexcept {
    p.size = Unit(p.size);
    p.damping = Unit(p.damping);
    p.wet = p.bypass ? 0.0f : Unit(p.wet);
    p.dry = p.bypass ? 1.0f : Unit(p.dry);
    for (auto& seconds : p.rt60)
        seconds = std::isfinite(seconds) ? std::clamp(seconds, 0.3f, 4.0f) : 1.0f;
    p.rt60.back() = std::max(0.3f, p.rt60.back() * (1.0f - 0.75f * p.damping));
    return p;
}

struct ReverbChannel {
    ipl::ReverbEffect effect;
    ipl::ReverbEffect::Frame input{};
    ipl::ReverbEffect::Frame output{};
    std::vector<float> preDelay;

    ReverbChannel(int rate, float scale)
        : effect(rate, scale)
        , preDelay(static_cast<std::size_t>(rate) / 40u) {}

    void clear() noexcept {
        effect.reset();
        input.fill(0);
        output.fill(0);
        std::fill(preDelay.begin(), preDelay.end(), 0.0f);
    }
};
} // namespace

struct DiffuseReverb::DiffuseReverbState {
    // Producer and consumer each own one slot. An exchange transfers ownership
    // of the middle slot, coalescing control updates without retries or waits.
    std::array<DiffuseReverbParams, 3> slots{};
    unsigned writer = 0;
    std::atomic<unsigned> middle{1};
    unsigned reader = 2;

    DiffuseReverbParams current;
    const unsigned rampFrames;
    float sendGain;
    unsigned remaining = 0;
    const unsigned tailFrames;
    unsigned active = 0;
    std::size_t frame = 0;
    std::size_t tap = 0;
    std::array<ReverbChannel, 2> channels;
    ReverbStage* downstream;

    DiffuseReverbState(unsigned rate, DiffuseReverbParams initial, ReverbStage* next)
        : current(Sanitize(initial))
        , rampFrames(rate / 50u)
        , sendGain(initial.bypass ? 0.0f : 1.0f)
        , tailFrames(rate * 9u)
        , channels{ReverbChannel(static_cast<int>(rate), 1.5f),
                   ReverbChannel(static_cast<int>(rate), 2.0f)}
        , downstream(next) {
        slots[reader] = current;
    }

    void receive() noexcept {
        if ((middle.load(std::memory_order_relaxed) & kPending) != 0) {
            reader = middle.exchange(reader, std::memory_order_acq_rel) & ~kPending;
            remaining = rampFrames;
        }
    }

    void advance() noexcept {
        if (remaining == 0)
            return;
        const auto& target = slots[reader];
        if (--remaining == 0) {
            current = target;
            sendGain = target.bypass ? 0.0f : 1.0f;
            return;
        }
        const float step = 1.0f / static_cast<float>(remaining + 1u);
        sendGain += step * ((target.bypass ? 0.0f : 1.0f) - sendGain);
        current.wet += step * (target.wet - current.wet);
        current.dry += step * (target.dry - current.dry);
        current.size += step * (target.size - current.size);
        for (std::size_t i = 0; i < current.rt60.size(); ++i)
            current.rt60[i] += step * (target.rt60[i] - current.rt60[i]);
    }

    void render(float* samples) noexcept {
        advance();
        // Feed silence while bypassed and drain the old room. Bound the work
        // after the last input even if decay changes during the tail.
        for (std::size_t i = 0; i < channels.size(); ++i) {
            auto& channel = channels[i];
            const float dry = std::isfinite(samples[i]) ? samples[i] : 0.0f;
            const float send = sendGain * std::clamp(dry, -1.0f, 1.0f);
            if (send != 0)
                active = tailFrames;
            channel.input[frame] = std::lerp(send, channel.preDelay[tap], current.size);
            channel.preDelay[tap] = send;
            samples[i] = current.dry * dry + current.wet * channel.output[frame];
        }
        if (++tap == channels.front().preDelay.size())
            tap = 0;
        if (active != 0 && --active == 0) {
            for (auto& channel : channels)
                channel.clear();
        }
        // A fixed block of latency only on the wet path. Callback sizes need
        // not be multiples of the library frame size.
        if (++frame == ipl::ReverbEffect::kFrameSize) {
            frame = 0;
            if (active != 0)
                for (auto& channel : channels)
                    channel.effect.apply(current.rt60, channel.input, channel.output);
        }
    }
};

DiffuseReverb::DiffuseReverb(std::uint32_t sampleRate,
                             DiffuseReverbParams initial,
                             ReverbStage* downstream)
    : m_state(std::make_unique<DiffuseReverbState>(
          std::clamp(sampleRate, 24000u, 96000u), initial, downstream)) {}

DiffuseReverb::~DiffuseReverb() = default;

void DiffuseReverb::set_parameters(DiffuseReverbParams params) noexcept {
    auto& state = *m_state;
    state.slots[state.writer] = Sanitize(params);
    state.writer =
        state.middle.exchange(state.writer | kPending, std::memory_order_acq_rel) & ~kPending;
}

void DiffuseReverb::process(std::span<float> stereo) noexcept {
    auto& state = *m_state;
    state.receive();
    const auto count = stereo.size() - stereo.size() % 2u;
    for (std::size_t i = 0; i < count; i += 2)
        state.render(stereo.data() + i);
    if (state.downstream)
        state.downstream->process(stereo.first(count));
}

} // namespace Luminumbra::Client::Audio
