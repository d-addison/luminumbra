#pragma once

#include "RenderMeasurement.h"

#include <filesystem>
#include <fstream>
#include <locale>
#include <ostream>

namespace Luminumbra::Client::Measurement {

inline constexpr std::size_t kGpuPassTimingFrameRing = 4;

// Pair for a counter of unknown width: no wrap is assumed, so a non-advancing pair is invalid.
inline std::optional<double> gpu_timestamp_pair_ms(std::uint64_t begin, std::uint64_t end) {
    if (end <= begin)
        return std::nullopt;
    return static_cast<double>(end - begin) / 1e6;
}

// Pair for a counter that reports `counter_bits` (1..64) significant bits. Elapsed ticks are
// taken modulo 2^counter_bits so a pair that crosses a wrap stays valid. Timestamps outside the
// counter width, an unusable width and a zero elapsed span are unavailable. A full 64-bit
// nanosecond counter cannot wrap in practice, so a reversed 64-bit pair stays unavailable.
inline std::optional<double>
gpu_timestamp_pair_ms(std::uint64_t begin, std::uint64_t end, unsigned counter_bits) {
    if (counter_bits == 0 || counter_bits > 64)
        return std::nullopt;
    const std::uint64_t mask =
        counter_bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << counter_bits) - 1;
    if ((begin & ~mask) != 0 || (end & ~mask) != 0 || (counter_bits == 64 && end < begin))
        return std::nullopt;
    const std::uint64_t elapsed = (end - begin) & mask;
    if (elapsed == 0)
        return std::nullopt;
    return static_cast<double>(elapsed) / 1e6;
}

enum class GpuPassTimingStatus : std::uint8_t {
    Ok,
    Dropped,
    Unsupported
};

inline const char* gpu_pass_timing_status_name(GpuPassTimingStatus status) {
    switch (status) {
        case GpuPassTimingStatus::Ok:
            return "ok";
        case GpuPassTimingStatus::Dropped:
            return "dropped";
        case GpuPassTimingStatus::Unsupported:
            return "unsupported";
    }
    return "unsupported";
}

struct GpuPassTimingFrame {
    std::uint64_t frame = 0;
    std::uint64_t sequence = 0;
    GpuPassTimingStatus status = GpuPassTimingStatus::Ok;
    std::array<bool, kPassCount> issued{};
    std::array<std::optional<double>, kPassCount> ms{};
};

static_assert(std::string_view(kPassNames[16]) == "foliage_count" &&
              std::string_view(kPassNames[17]) == "foliage_prefix" &&
              std::string_view(kPassNames[18]) == "foliage_emit");

inline constexpr bool gpu_pass_timing_covered(std::size_t pass) {
    return pass < kPassCount && pass != 16 && pass != 17 && pass != 18;
}

template<class Backend>
class GpuPassTimingRing {
public:
    explicit GpuPassTimingRing(Backend backend = {})
        : backend_(backend) {}
    GpuPassTimingRing(const GpuPassTimingRing&) = delete;
    GpuPassTimingRing& operator=(const GpuPassTimingRing&) = delete;
    ~GpuPassTimingRing() {
        shutdown();
    }

    void initialize(bool enabled) {
        if (!enabled || enabled_)
            return;
        enabled_ = true;
        supported_ = backend_.supported();
        if (supported_) {
            if constexpr (kBackendReportsCounterBits)
                counter_bits_ = static_cast<unsigned>(backend_.counter_bits());
            for (auto& slot : slots_)
                backend_.create(slot.queries.data(), slot.queries.size());
        }
    }
    bool enabled() const {
        return enabled_;
    }
    bool supported() const {
        return supported_;
    }
    // Presentation ownership is independent of render calls, including cached frames.
    // Re-entering before a swap keeps all submissions in the same bounded slot.
    void begin_presentation() {
        if (!enabled_ || presentation_open_)
            return;
        presentation_open_ = true;
        if (supported_)
            begin_frame(presentation_count_ + 1);
    }
    void discard_presentation() {
        if (!enabled_ || !presentation_open_)
            return;
        active_ = nullptr;
        presentation_open_ = false;
        // The open slot is not pending. Reuse its sequence, preserving the pending FIFO
        // even if acquiring this slot already dropped the oldest pending frame.
        if (supported_)
            --next_sequence_;
    }
    void end_presentation() {
        if (!enabled_)
            return;
        begin_presentation();
        if (!supported_)
            begin_frame(presentation_count_ + 1);
        end_frame();
        presentation_open_ = false;
        ++presentation_count_;
    }
    // Finalize only completed presentations. Never wait for the GPU on exit.
    void finish_presentations() {
        active_ = nullptr;
        presentation_open_ = false;
        poll();
        // At most four unresolved presentations remain in the query ring.
        while (pending_count_ != 0) {
            auto& slot = slots_[read_sequence_ % slots_.size()];
            slot.frame.status = GpuPassTimingStatus::Dropped;
            publish(slot.frame);
            slot.pending = false;
            ++dropped_frames_;
            ++read_sequence_;
            --pending_count_;
        }
    }
    void begin_frame(std::uint64_t label) {
        if (!enabled_)
            return;
        end_frame();
        poll();
        if (!supported_) {
            GpuPassTimingFrame frame;
            frame.frame = label;
            frame.status = GpuPassTimingStatus::Unsupported;
            publish(frame);
            return;
        }
        auto& slot = slots_[next_sequence_ % slots_.size()];
        if (slot.pending) {
            // A full four-frame ring drops its oldest unresolved frame, never waits.
            slot.frame.status = GpuPassTimingStatus::Dropped;
            publish(slot.frame);
            ++dropped_frames_;
            ++read_sequence_;
            --pending_count_;
        }
        slot.frame = {};
        slot.frame.frame = label;
        slot.frame.sequence = next_sequence_++;
        slot.begun = {};
        slot.ended = {};
        slot.repeated = {};
        slot.pending = false;
        active_ = &slot;
    }
    void begin_pass(std::size_t pass) {
        if (!active_ || !gpu_pass_timing_covered(pass))
            return;
        active_->repeated[pass] =
            active_->repeated[pass] || active_->begun[pass] || active_->ended[pass];
        active_->begun[pass] = true;
        active_->frame.issued[pass] = true;
        backend_.stamp(active_->queries[1 + 2 * pass]);
    }
    void end_pass(std::size_t pass) {
        if (!active_ || !gpu_pass_timing_covered(pass))
            return;
        active_->repeated[pass] =
            active_->repeated[pass] || active_->ended[pass] || !active_->begun[pass];
        active_->ended[pass] = true;
        active_->frame.issued[pass] = true;
        backend_.stamp(active_->queries[2 + 2 * pass]);
    }
    void end_frame() {
        if (!active_)
            return;
        backend_.stamp(active_->queries[0]);
        active_->pending = true;
        active_ = nullptr;
        ++pending_count_;
        poll();
    }
    void poll() {
        if (!enabled_ || !supported_)
            return;
        // At most four slots, each with 21 passes, in submission order.
        while (pending_count_ != 0) {
            auto& slot = slots_[read_sequence_ % slots_.size()];
            if (!backend_.available(slot.queries[0]))
                break;
            for (std::size_t pass = 0; pass < kPassCount; ++pass) {
                if (!slot.frame.issued[pass] || !slot.begun[pass] || !slot.ended[pass] ||
                    slot.repeated[pass])
                    continue;
                const auto begin_query = slot.queries[1 + 2 * pass];
                const auto end_query = slot.queries[2 + 2 * pass];
                if (!backend_.available(begin_query) || !backend_.available(end_query))
                    continue;
                const auto begin = backend_.result(begin_query);
                const auto end = backend_.result(end_query);
                slot.frame.ms[pass] = pair_ms(begin, end);
            }
            publish(slot.frame);
            slot.pending = false;
            ++read_sequence_;
            --pending_count_;
        }
    }
    bool pop(GpuPassTimingFrame& out) {
        if (!enabled_ || result_count_ == 0)
            return false;
        out = results_[result_head_];
        result_head_ = (result_head_ + 1) % results_.size();
        --result_count_;
        return true;
    }
    void shutdown() {
        if (!enabled_)
            return;
        if (supported_) {
            for (const auto& slot : slots_)
                backend_.destroy(slot.queries.data(), slot.queries.size());
        }
        enabled_ = false;
        supported_ = false;
        counter_bits_ = 0;
        active_ = nullptr;
        presentation_open_ = false;
        presentation_count_ = 0;
        slots_ = {};
        pending_count_ = 0;
        next_sequence_ = 0;
        read_sequence_ = 0;
        result_count_ = 0;
        result_head_ = 0;
    }
    std::uint64_t dropped_frames() const {
        return dropped_frames_;
    }
    std::uint64_t lost_results() const {
        return lost_results_;
    }

private:
    void publish(const GpuPassTimingFrame& frame) {
        if (result_count_ == results_.size()) {
            result_head_ = (result_head_ + 1) % results_.size();
            --result_count_;
            ++lost_results_;
        }
        results_[(result_head_ + result_count_) % results_.size()] = frame;
        ++result_count_;
    }
    struct Slot {
        std::array<std::uint32_t, 1 + 2 * kPassCount> queries{};
        GpuPassTimingFrame frame;
        std::array<bool, kPassCount> begun{}, ended{}, repeated{};
        bool pending = false;
    };
    // Backends that report their timestamp counter width get wrap-aware pairs; others keep the
    // non-wrapping rule.
    static constexpr bool kBackendReportsCounterBits =
        requires(Backend& backend) { backend.counter_bits(); };
    std::optional<double> pair_ms(std::uint64_t begin, std::uint64_t end) const {
        if constexpr (kBackendReportsCounterBits)
            return gpu_timestamp_pair_ms(begin, end, counter_bits_);
        else
            return gpu_timestamp_pair_ms(begin, end);
    }
    Backend backend_;
    unsigned counter_bits_ = 0;
    bool enabled_ = false, supported_ = false;
    bool presentation_open_ = false;
    std::uint64_t presentation_count_ = 0;
    std::array<Slot, kGpuPassTimingFrameRing> slots_{};
    Slot* active_ = nullptr;
    std::uint64_t next_sequence_ = 0, read_sequence_ = 0;
    std::size_t pending_count_ = 0;
    // Bounded, allocation-free FIFO: retain the newest 16 published results.
    std::array<GpuPassTimingFrame, 16> results_{};
    std::size_t result_head_ = 0, result_count_ = 0;
    std::uint64_t dropped_frames_ = 0, lost_results_ = 0;
};

inline void write_gpu_pass_timing_number(std::ostream& output, double value) {
    std::array<char, 64> buffer{};
    const auto [end, error] = std::to_chars(
        buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed, 4);
    if (error != std::errc{}) {
        output.setstate(std::ios::failbit);
        return;
    }
    output.write(buffer.data(), end - buffer.data());
}

inline void write_gpu_pass_timing_csv_header(std::ostream& output) {
    output << "frame,sequence,status";
    for (const auto* name : kPassNames)
        output << ',' << name;
    output << '\n';
}

inline void write_gpu_pass_timing_csv_row(std::ostream& output, const GpuPassTimingFrame& frame) {
    // Integer labels also ignore the caller's locale and formatting flags.
    std::array<char, 32> buffer{};
    for (const auto label : {frame.frame, frame.sequence}) {
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), label);
        output.write(buffer.data(), converted.ptr - buffer.data());
        output << ',';
    }
    output << gpu_pass_timing_status_name(frame.status);
    for (std::size_t pass = 0; pass < kPassCount; ++pass) {
        output << ',';
        if (!gpu_pass_timing_covered(pass))
            output << "not_instrumented";
        else if (frame.status != GpuPassTimingStatus::Ok)
            output << "unavailable";
        else if (frame.ms[pass].has_value() && std::isfinite(*frame.ms[pass]) &&
                 *frame.ms[pass] >= 0)
            write_gpu_pass_timing_number(output, *frame.ms[pass]);
        else
            output << (frame.issued[pass] ? "unavailable" : "not_run");
    }
    output << '\n';
}

class GpuPassTimingSummary {
public:
    void add(const GpuPassTimingFrame& frame) {
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            auto& stats = passes_[pass];
            if (!gpu_pass_timing_covered(pass))
                continue;
            if (frame.status == GpuPassTimingStatus::Ok && frame.ms[pass].has_value() &&
                std::isfinite(*frame.ms[pass]) && *frame.ms[pass] >= 0) {
                ++stats.with_value;
                if (stats.values.size() < kSampleLimit) {
                    if (stats.values.empty()) {
                        stats.values.reserve(kSampleLimit);
                        stats.random_state =
                            0x6a09e667f3bcc909ULL ^ static_cast<std::uint64_t>(pass);
                    }
                    stats.values.push_back(*frame.ms[pass]);
                } else {
                    ++samples_not_stored_;
                    const auto index = stats.sample_index(stats.with_value);
                    if (index < kSampleLimit)
                        stats.values[static_cast<std::size_t>(index)] = *frame.ms[pass];
                }
            } else if (frame.status != GpuPassTimingStatus::Ok || frame.issued[pass]) {
                ++stats.unavailable;
            } else {
                ++stats.not_run;
            }
        }
    }
    std::uint64_t samples_not_stored() const {
        return samples_not_stored_;
    }
    void write(std::ostream& output) const {
        output << "pass,frames_with_value,frames_unavailable,frames_not_run,p50_ms,p99_ms\n";
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            const auto& stats = passes_[pass];
            output << kPassNames[pass] << ',' << stats.with_value << ',' << stats.unavailable << ','
                   << stats.not_run << ',';
            if (stats.values.empty()) {
                output << "unavailable,unavailable\n";
            } else {
                write_gpu_pass_timing_number(output, percentile(stats.values, 0.5));
                output << ',';
                write_gpu_pass_timing_number(output, percentile(stats.values, 0.99));
                output << '\n';
            }
        }
        // An aggregate count row preserves the six-column, comment-free CSV schema.
        output << "samples_not_stored," << samples_not_stored_ << ",0,0,unavailable,unavailable\n";
    }

private:
    // A uniform reservoir of at most 65536 values per pass represents the whole run.
    // Values counted beyond capacity are reported, including reservoir replacements.
    static constexpr std::size_t kSampleLimit = 65536;
    struct PassStats {
        std::vector<double> values;
        std::uint64_t with_value = 0, unavailable = 0, not_run = 0;
        std::uint64_t random_state = 0;
        std::uint64_t sample_index(std::uint64_t count) {
            // Splitmix64 uses specified unsigned arithmetic on every platform.
            auto bits = (random_state += 0x9e3779b97f4a7c15ULL);
            bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ULL;
            bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebULL;
            return (bits ^ (bits >> 31)) % count;
        }
    };
    std::array<PassStats, kPassCount> passes_{};
    std::uint64_t samples_not_stored_ = 0;
};

class GpuPassTimingRecorder {
public:
    GpuPassTimingRecorder(bool enabled, const std::filesystem::path& logs)
        : enabled_(enabled) {
        if (!enabled_)
            return;
        logs_ = logs;
        std::error_code error;
        std::filesystem::create_directories(logs_, error);
        if (error)
            return;
        output_.imbue(std::locale::classic());
        output_.open(logs_ / "gpu-pass-timing.csv");
        if (output_)
            write_gpu_pass_timing_csv_header(output_);
    }
    bool active() const {
        return enabled_ && !finished_ && output_.is_open() && output_.good();
    }
    bool record(const GpuPassTimingFrame& frame) {
        if (!enabled_)
            return true;
        if (!active())
            return false;
        write_gpu_pass_timing_csv_row(output_, frame);
        if (!output_)
            return false;
        summary_.add(frame);
        return true;
    }
    bool finish() {
        if (!enabled_)
            return true;
        if (finished_)
            return finish_ok_;
        finished_ = true;
        if (!output_.is_open())
            return false;
        output_.flush();
        const bool rows_ok = output_.good();
        output_.close();
        if (!rows_ok || output_.fail())
            return false;
        std::ofstream summary_output;
        summary_output.imbue(std::locale::classic());
        summary_output.open(logs_ / "gpu-pass-timing-summary.csv");
        if (!summary_output)
            return false;
        summary_.write(summary_output);
        summary_output.flush();
        const bool summary_ok = summary_output.good();
        summary_output.close();
        finish_ok_ = summary_ok && !summary_output.fail();
        return finish_ok_;
    }

private:
    bool enabled_ = false, finished_ = false, finish_ok_ = false;
    std::filesystem::path logs_;
    std::ofstream output_;
    GpuPassTimingSummary summary_;
};

} // namespace Luminumbra::Client::Measurement
