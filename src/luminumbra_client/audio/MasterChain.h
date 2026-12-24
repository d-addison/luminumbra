#pragma once

// The last stage before the device: a loudness guard, then a look-ahead
// true-peak limiter. Runs on the audio thread and never allocates after
// construction.

#include "audio/LoudnessMeter.h"
#include "audio/Spatializer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Client::Audio {

// Turns the whole mix down slowly when five seconds of it are louder than the
// limit. It never turns anything up, so quiet scenes stay quiet.
class LoudnessGuard {
public:
    static constexpr std::size_t kHopFrames = 4'800;
    static constexpr std::size_t kHops =
        50; // Five seconds, the window the owner's mix was judged on.
    static constexpr float kDownDbPerSecond = 2.0f;
    static constexpr float kUpDbPerSecond = 0.5f;
    static constexpr float kMaxReductionDb = 18.0f;

    [[nodiscard]] float Process(float left, float right, float max_lufs) noexcept {
        const double l = filters_[0].Process(left);
        const double r = filters_[1].Process(right);
        hop_power_ += l * l + r * r;
        if (++hop_frames_ == kHopFrames)
            FinishHop(max_lufs);
        reduction_db_ += step_db_;
        gain_ *= step_gain_;
        return gain_;
    }

    [[nodiscard]] float ReductionDb() const noexcept {
        return reduction_db_;
    }

private:
    void FinishHop(float max_lufs) noexcept {
        hops_[hop_] = hop_power_ / static_cast<double>(kHopFrames);
        hop_ = (hop_ + 1) % kHops;
        hop_power_ = 0.0;
        hop_frames_ = 0;
        for (auto& filter : filters_)
            filter.Flush();
        double power = 0.0;
        for (const double value : hops_)
            power += value;
        const auto loudness = static_cast<float>(PowerToLufs(power / static_cast<double>(kHops)));
        const float wanted = std::clamp(loudness - max_lufs, 0.0f, kMaxReductionDb);
        constexpr float hop_seconds =
            static_cast<float>(kHopFrames) / static_cast<float>(kMixSampleRate);
        const float change = std::clamp(
            wanted - reduction_db_, -kUpDbPerSecond * hop_seconds, kDownDbPerSecond * hop_seconds);
        gain_ = DbToGain(-reduction_db_); // Drop accumulated rounding once per hop.
        step_db_ = change / static_cast<float>(kHopFrames);
        step_gain_ = DbToGain(-step_db_);
    }

    std::array<KWeightingFilter, 2> filters_{};
    std::array<double, kHops> hops_{};
    std::size_t hop_ = 0;
    std::size_t hop_frames_ = 0;
    double hop_power_ = 0.0;
    float reduction_db_ = 0.0f;
    float gain_ = 1.0f;
    float step_db_ = 0.0f;
    float step_gain_ = 1.0f;
};

// Keeps the true peak at or below the ceiling. The gain reaches its lowest point
// before the peak arrives, so nothing is clipped.
class TruePeakLimiter {
public:
    static constexpr std::size_t kWindow = 240; // 5 ms
    static constexpr std::size_t kLatencyFrames = kWindow - 1 + TruePeakFilter::kDelay;
    static constexpr float kReleaseSeconds = 0.15f;

    TruePeakLimiter() {
        averages_.fill(1.0f);
        sum_ = static_cast<double>(kWindow);
    }

    void Process(float& left, float& right, float ceiling) noexcept {
        const float peak = std::max(peaks_[0].Process(left), peaks_[1].Process(right));
        const float wanted = peak > ceiling ? ceiling / peak : 1.0f;

        // Lowest wanted gain of the last kWindow frames, from a queue kept in rising order.
        while (queue_size_ > 0 && queue_[Back()].gain >= wanted)
            --queue_size_;
        queue_[(queue_head_ + queue_size_) % queue_.size()] = {frame_, wanted};
        ++queue_size_;
        if (queue_[queue_head_].frame + kWindow <= frame_) {
            queue_head_ = (queue_head_ + 1) % queue_.size();
            --queue_size_;
        }
        const float held = queue_[queue_head_].gain;
        envelope_ = std::min(held, envelope_ + (held - envelope_) * kRelease);

        const std::size_t index = frame_ % kWindow;
        sum_ += static_cast<double>(envelope_) - static_cast<double>(averages_[index]);
        averages_[index] = envelope_;
        const auto gain = static_cast<float>(sum_ / static_cast<double>(kWindow));

        auto& delayed = delay_[frame_ % delay_.size()];
        const std::array<float, 2> out = delayed;
        delayed = {left, right};
        left = out[0] * gain;
        right = out[1] * gain;
        gain_ = gain;
        ++frame_;
    }

    [[nodiscard]] float Gain() const noexcept {
        return gain_;
    }

private:
    struct Entry {
        std::uint64_t frame = 0;
        float gain = 1.0f;
    };
    // 1 - exp(-1 / (release * rate)), close enough for a slow release.
    static constexpr float kRelease = 1.0f / (kReleaseSeconds * static_cast<float>(kMixSampleRate));

    [[nodiscard]] std::size_t Back() const noexcept {
        return (queue_head_ + queue_size_ - 1) % queue_.size();
    }

    std::array<TruePeakFilter, 2> peaks_{};
    std::array<Entry, kWindow + 1> queue_{};
    std::size_t queue_head_ = 0;
    std::size_t queue_size_ = 0;
    std::array<float, kWindow> averages_{};
    std::array<std::array<float, 2>, kLatencyFrames> delay_{};
    double sum_ = 0.0;
    float envelope_ = 1.0f;
    float gain_ = 1.0f;
    std::uint64_t frame_ = 0;
};

} // namespace Luminumbra::Client::Audio
