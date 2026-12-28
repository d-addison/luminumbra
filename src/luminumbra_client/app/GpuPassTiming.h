#pragma once

#include "RenderMeasurement.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <locale>
#include <ostream>
#include <string>
#include <string_view>

namespace Luminumbra::Client::Measurement {

inline constexpr std::size_t kGpuPassTimingFrameRing = 4;

// Keep the benchmark and its original CSV export stable. The paired report also
// covers nested scopes and stages that have no benchmark timer.
inline constexpr auto kAttributedPassNames = [] {
    constexpr auto groups = std::to_array<const char*>({
        "terrain",
        "local_shadow",
        "instanced_static_mesh",
        "tree_impostors",
        "authored_mesh",
        "skinned_mesh",
        "far_lod",
        "far_water",
        "far_world",
        "plant_procgen",
        "ground_decals",
        "waterfall",
        "glass_oit_accum",
        "glass_oit_resolve",
        "weather_opaque_snapshot",
        "god_rays_opaque_snapshot",
        "weather_overlay",
        "god_rays",
        "foliage_draw",
        "luminance_meter",
        "lightning_overlay",
        "debug_view",
        "hiz_pyramid",
        "UI",
        "rml_ui",
        "world_loading",
        "impostor_bake",
    });
    std::array<const char*, kPassCount + groups.size()> names{};
    std::copy(kPassNames.begin(), kPassNames.end(), names.begin());
    std::copy(groups.begin(), groups.end(), names.begin() + kPassCount);
    return names;
}();
inline constexpr auto kAttributedPassCount = kAttributedPassNames.size();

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
    std::uint64_t attribution_frame = 0; // Normal main-loop swap only.
    std::array<bool, kAttributedPassCount> issued{};
    std::array<std::optional<double>, kAttributedPassCount> ms{}, cpu_ms{};
    // The pass that was open when this one began, plus one; 0 means a top-level pass. Pass times
    // are inclusive, so a nested pass is also part of its parent's time: a report must not add them
    // up.
    std::array<std::uint8_t, kAttributedPassCount> parent_plus_one{};
};

static_assert(std::string_view(kPassNames[16]) == "foliage_count" &&
              std::string_view(kPassNames[17]) == "foliage_prefix" &&
              std::string_view(kPassNames[18]) == "foliage_emit");

// Coverage of the original GPU-only CSV accepted by check_gpu_pass_timing.py.
inline constexpr bool gpu_pass_timing_covered(std::size_t pass) {
    return pass < kPassCount && pass != 16 && pass != 17 && pass != 18;
}

template<class Backend, class Clock = std::chrono::steady_clock>
class GpuPassTimingRing {
public:
    explicit GpuPassTimingRing(Backend backend = {})
        : backend_(backend) {}
    GpuPassTimingRing(const GpuPassTimingRing&) = delete;
    GpuPassTimingRing& operator=(const GpuPassTimingRing&) = delete;
    ~GpuPassTimingRing() {
        shutdown();
    }

    void initialize(bool enabled, bool hardware = true) {
        if (!enabled || enabled_)
            return;
        enabled_ = true;
        supported_ = hardware && backend_.supported();
        if (supported_) {
            counter_bits_ = gpu_timestamp_backend_counter_bits(backend_);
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
    void end_presentation(std::uint64_t attribution_frame = 0) {
        if (!enabled_)
            return;
        begin_presentation();
        active_->frame.attribution_frame = attribution_frame;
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
        if (supported_)
            slot.frame.sequence = next_sequence_++;
        else
            slot.frame.status = GpuPassTimingStatus::Unsupported;
        slot.begun = {};
        slot.ended = {};
        slot.repeated = {};
        slot.open_depth = 0;
        slot.pending = false;
        active_ = &slot;
        if (supported_)
            backend_.stamp(slot.queries[1 + 2 * kAttributedPassCount]);
    }
    std::size_t begin_group(std::string_view label) {
        // The scheduled foliage pass and the scatter container both use
        // "foliage". Only the three individual dispatch groups are additional.
        for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
            if (!gpu_pass_timing_covered(pass) && label == kAttributedPassNames[pass]) {
                begin_pass(pass);
                return pass;
            }
        }
        return kAttributedPassCount;
    }
    void begin_pass(std::size_t pass) {
        if (!active_ || pass >= kAttributedPassCount)
            return;
        active_->repeated[pass] =
            active_->repeated[pass] || active_->begun[pass] || active_->ended[pass];
        active_->begun[pass] = true;
        active_->frame.issued[pass] = true;
        active_->frame.cpu_ms[pass].reset();
        // Record the engine's own nesting: the innermost scope still open when this one begins.
        active_->frame.parent_plus_one[pass] =
            active_->open_depth == 0
                ? 0
                : static_cast<std::uint8_t>(active_->open[active_->open_depth - 1] + 1);
        if (active_->open_depth < active_->open.size())
            active_->open[active_->open_depth++] = static_cast<std::uint8_t>(pass);
        if (supported_)
            backend_.stamp(active_->queries[1 + 2 * pass]);
        active_->start[pass] = Clock::now();
    }
    void end_pass(std::size_t pass) {
        if (!active_ || pass >= kAttributedPassCount)
            return;
        active_->repeated[pass] =
            active_->repeated[pass] || active_->ended[pass] || !active_->begun[pass];
        active_->ended[pass] = true;
        active_->frame.issued[pass] = true;
        for (std::size_t depth = active_->open_depth; depth > 0; --depth) {
            if (active_->open[depth - 1] == pass) {
                active_->open_depth = depth - 1;
                break;
            }
        }
        auto& cpu = active_->frame.cpu_ms[pass];
        if (active_->repeated[pass])
            cpu.reset();
        else
            cpu = std::chrono::duration<double, std::milli>(Clock::now() - active_->start[pass])
                      .count();
        if (supported_)
            backend_.stamp(active_->queries[2 + 2 * pass]);
    }
    void end_frame() {
        if (!active_)
            return;
        if (!supported_) {
            publish(active_->frame);
            active_ = nullptr;
            return;
        }
        backend_.stamp(active_->queries[0]);
        active_->pending = true;
        active_ = nullptr;
        ++pending_count_;
        poll();
    }
    void poll() {
        if (!enabled_ || !supported_)
            return;
        // At most four slots in submission order.
        while (pending_count_ != 0) {
            auto& slot = slots_[read_sequence_ % slots_.size()];
            if (!backend_.available(slot.queries[0]))
                break;
            const auto frame_begin_query = slot.queries[1 + 2 * kAttributedPassCount];
            const auto frame_end_query = slot.queries[0];
            bool frame_advances = false;
            if (backend_.available(frame_begin_query) && backend_.available(frame_end_query)) {
                const auto frame_begin = backend_.result(frame_begin_query);
                const auto frame_end = backend_.result(frame_end_query);
                frame_advances = pair_ms(frame_begin, frame_end).has_value();
            }
            for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
                if (!slot.frame.issued[pass] || !slot.begun[pass] || !slot.ended[pass] ||
                    slot.repeated[pass])
                    continue;
                const auto begin_query = slot.queries[1 + 2 * pass];
                const auto end_query = slot.queries[2 + 2 * pass];
                if (!backend_.available(begin_query) || !backend_.available(end_query))
                    continue;
                const auto begin = backend_.result(begin_query);
                const auto end = backend_.result(end_query);
                slot.frame.ms[pass] = gpu_timestamp_backend_pass_ms<Backend>(
                    begin, end, counter_bits_, frame_advances);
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
        // End sentinel, pass endpoints, then the independent frame-begin query.
        std::array<typename Backend::Query, 2 + 2 * kAttributedPassCount> queries{};
        GpuPassTimingFrame frame;
        std::array<typename Clock::time_point, kAttributedPassCount> start{};
        std::array<bool, kAttributedPassCount> begun{}, ended{}, repeated{};
        // Passes begun and not yet ended, outermost first (nesting depth is far below 16).
        std::array<std::uint8_t, 16> open{};
        std::size_t open_depth = 0;
        bool pending = false;
    };
    std::optional<double> pair_ms(std::uint64_t begin, std::uint64_t end) const {
        return gpu_timestamp_backend_pair_ms<Backend>(begin, end, counter_bits_);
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
        else if (const auto& ms = frame.ms[pass]; ms && std::isfinite(*ms) && *ms >= 0)
            write_gpu_pass_timing_number(output, *ms);
        else
            output << (frame.issued[pass] ? "unavailable" : "not_run");
    }
    output << '\n';
}

inline void write_pass_attribution(std::ostream& out, const GpuPassTimingFrame& frame) {
    for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
        if (!frame.issued[pass])
            continue;
        out << frame.frame << ',';
        if (frame.attribution_frame)
            out << frame.attribution_frame;
        out << ',' << gpu_pass_timing_status_name(frame.status) << ',' << kAttributedPassNames[pass]
            << ',';
        if (const auto& cpu = frame.cpu_ms[pass])
            write_gpu_pass_timing_number(out, *cpu);
        else
            out << "unavailable";
        out << ',';
        if (const auto& gpu = frame.ms[pass]; frame.status == GpuPassTimingStatus::Ok && gpu)
            write_gpu_pass_timing_number(out, *gpu);
        else
            out << "unavailable";
        out << ',';
        if (const auto parent = frame.parent_plus_one[pass]; parent != 0)
            out << kAttributedPassNames[parent - 1];
        out << '\n';
    }
}

class GpuPassTimingSummary {
public:
    void add(const GpuPassTimingFrame& frame) {
        for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
            auto& stats = passes_[pass];
            if (const auto& cpu = frame.cpu_ms[pass])
                cpu_[pass].add(*cpu, pass);
            const auto& gpu = frame.ms[pass];
            if (frame.status == GpuPassTimingStatus::Ok && gpu && std::isfinite(*gpu) &&
                *gpu >= 0) {
                stats.add(*gpu, pass);
                if (gpu_pass_timing_covered(pass) && stats.with_value > kSampleLimit)
                    ++samples_not_stored_;
            } else if (frame.issued[pass]) {
                ++stats.unavailable;
            } else {
                ++stats.not_run;
                if (frame.status != GpuPassTimingStatus::Ok)
                    ++stats.not_run_without_gpu;
            }
        }
    }
    std::uint64_t samples_not_stored() const {
        return samples_not_stored_;
    }
    void write(std::ostream& output) const {
        output << "pass,frames_with_value,frames_unavailable,frames_not_run,p50_ms,p99_ms\n";
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            if (gpu_pass_timing_covered(pass))
                write_gpu_stats(output, pass, true);
            else
                output << kPassNames[pass] << ",0,0,0,unavailable,unavailable";
            output << '\n';
        }
        // An aggregate count row preserves the six-column, comment-free CSV schema.
        output << "samples_not_stored," << samples_not_stored_ << ",0,0,unavailable,unavailable\n";
    }

    void write_paired(std::ostream& output) const {
        output << "pass,gpu_frames,gpu_unavailable,not_run,gpu_p50_ms,gpu_p99_ms,"
                  "cpu_frames,cpu_p50_ms,cpu_p99_ms\n";
        for (std::size_t pass = 0; pass < kAttributedPassCount; ++pass) {
            write_gpu_stats(output, pass, false);
            output << ',' << cpu_[pass].with_value << ',';
            cpu_[pass].write_percentiles(output);
            output << '\n';
        }
    }

private:
    void write_gpu_stats(std::ostream& output, std::size_t pass, bool legacy) const {
        const auto& stats = passes_[pass];
        // The original CSV marks the entire swap unavailable on drop or unsupported GL.
        const auto missing = legacy ? stats.not_run_without_gpu : 0;
        output << kAttributedPassNames[pass] << ',' << stats.with_value << ','
               << stats.unavailable + missing << ',' << stats.not_run - missing << ',';
        stats.write_percentiles(output);
    }
    // A uniform reservoir of at most 65536 values per pass represents the whole run.
    // Values counted beyond capacity are reported, including reservoir replacements.
    static constexpr std::size_t kSampleLimit = 65536;
    struct PassStats {
        std::vector<double> values;
        std::uint64_t with_value = 0, unavailable = 0, not_run = 0;
        std::uint64_t not_run_without_gpu = 0;
        std::uint64_t random_state = 0;
        void add(double value, std::size_t pass) {
            ++with_value;
            if (values.size() < kSampleLimit) {
                if (values.empty()) {
                    values.reserve(kSampleLimit);
                    random_state = 0x6a09e667f3bcc909ULL ^ static_cast<std::uint64_t>(pass);
                }
                values.push_back(value);
            } else {
                const auto index = sample_index(with_value);
                if (index < kSampleLimit)
                    values[static_cast<std::size_t>(index)] = value;
            }
        }
        void write_percentiles(std::ostream& output) const {
            if (values.empty()) {
                output << "unavailable,unavailable";
                return;
            }
            write_gpu_pass_timing_number(output, percentile(values, 0.5));
            output << ',';
            write_gpu_pass_timing_number(output, percentile(values, 0.99));
        }
        std::uint64_t sample_index(std::uint64_t count) {
            // Splitmix64 uses specified unsigned arithmetic on every platform.
            auto bits = (random_state += 0x9e3779b97f4a7c15ULL);
            bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ULL;
            bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebULL;
            return (bits ^ (bits >> 31)) % count;
        }
    };
    std::array<PassStats, kAttributedPassCount> passes_{}, cpu_{};
    std::uint64_t samples_not_stored_ = 0;
};

class GpuPassTimingRecorder {
public:
    GpuPassTimingRecorder(bool enabled,
                          const std::filesystem::path& logs,
                          std::string_view renderer_report)
        : enabled_(enabled) {
        if (!enabled_)
            return;
        logs_ = logs;
        std::error_code error;
        std::filesystem::create_directories(logs_, error);
        if (error)
            return;
        // Clear stale device evidence before replacing either CSV. Publish only after both close.
        renderer_output_.open(logs_ / "gpu-pass-timing.json");
        if (!renderer_output_)
            return;
        renderer_report_ = renderer_report;
        output_.imbue(std::locale::classic());
        output_.open(logs_ / "gpu-pass-timing.csv");
        if (output_)
            write_gpu_pass_timing_csv_header(output_);
        paired_.imbue(std::locale::classic());
        paired_.open(logs_ / "pass-attribution.csv");
        if (paired_)
            paired_ << "frame,attribution_frame,status,pass,cpu_ms,gpu_ms,parent\n";
    }
    bool active() const {
        return enabled_ && !finished_ && output_.is_open() && output_.good() && paired_.is_open() &&
               paired_.good();
    }
    bool record(const GpuPassTimingFrame& frame) {
        if (!enabled_)
            return true;
        if (!active())
            return false;
        write_gpu_pass_timing_csv_row(output_, frame);
        write_pass_attribution(paired_, frame);
        if (!output_ || !paired_)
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
        output_.close();
        paired_.close();
        if (output_.fail() || paired_.fail())
            return false;
        std::ofstream summary_output(logs_ / "gpu-pass-timing-summary.csv");
        std::ofstream paired_summary(logs_ / "pass-attribution-summary.csv");
        if (!summary_output || !paired_summary)
            return false;
        summary_output.imbue(std::locale::classic());
        paired_summary.imbue(std::locale::classic());
        summary_.write(summary_output);
        summary_.write_paired(paired_summary);
        summary_output.close();
        paired_summary.close();
        if (summary_output.fail() || paired_summary.fail())
            return false;
        renderer_output_ << renderer_report_ << '\n';
        renderer_output_.close();
        finish_ok_ = !renderer_output_.fail();
        return finish_ok_;
    }

private:
    bool enabled_ = false, finished_ = false, finish_ok_ = false;
    std::filesystem::path logs_;
    std::ofstream output_, paired_;
    std::ofstream renderer_output_;
    std::string renderer_report_;
    GpuPassTimingSummary summary_;
};

} // namespace Luminumbra::Client::Measurement
