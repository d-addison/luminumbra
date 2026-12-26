#pragma once

#include "../rendering/InstanceSubmissionStats.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Measurement {

inline constexpr std::size_t kMaxFrames = 18000;
inline int benchmark_frame_count(int argc, char* argv[]) {
    constexpr std::string_view flag = "--render-benchmark-frames";
    std::string_view value = "120";
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == flag) {
            value = i + 1 < argc ? std::string_view(argv[i + 1]) : std::string_view{};
            break;
        }
        if (arg.size() > flag.size() && arg.substr(0, flag.size()) == flag &&
            arg[flag.size()] == '=') {
            value = arg.substr(flag.size() + 1);
            break;
        }
    }
    if (value.empty())
        throw std::invalid_argument("Render benchmark requires 1..18000 measured frames");
    int count = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), count);
    if (error != std::errc{} || end != value.data() + value.size() || count < 1 ||
        count > static_cast<int>(kMaxFrames))
        throw std::invalid_argument("Render benchmark requires 1..18000 measured frames");
    return count;
}

inline constexpr std::size_t kLegacyPassCount = 11;
struct GpuTimingFrame {
    bool supported = false;
    std::uint64_t observed = 0;
    std::optional<std::uint64_t> producer;
    std::array<bool, kLegacyPassCount> pending{};
    // The producer frame did not record this pass, so its absence is not a lost sample.
    std::array<bool, kLegacyPassCount> skipped{};
    std::array<std::optional<double>, kLegacyPassCount> milliseconds{};
};

// Skybox includes both cloud sub-stages; only the first 19 intervals are disjoint.
inline constexpr std::size_t kSummedPassCount = 19;
inline constexpr std::size_t kPassCount = 21;
inline constexpr std::array<const char*, kPassCount> kPassNames = {
    "shadow",          "gbuffer",       "ssao",
    "ssao_blur",       "lighting",      "water",
    "skybox",          "particle",      "foliage",
    "aerial",          "final_blit",    "depth_blit_to_lighting",
    "opaque_snapshot", "froxel_inject", "froxel_integrate",
    "taau_resolve",    "foliage_count", "foliage_prefix",
    "foliage_emit",    "cloud_dome",    "cloud_composite",
};

// Mirror tools/perf/perf.py: linear interpolation at (n - 1) * fraction.
inline double percentile(std::vector<double> values, double fraction) {
    if (values.empty() || fraction < 0.0 || fraction > 1.0 || !std::isfinite(fraction))
        throw std::invalid_argument("percentile requires samples and a fraction in [0, 1]");
    std::sort(values.begin(), values.end());
    const double position = static_cast<double>(values.size() - 1) * fraction;
    const auto lower = static_cast<std::size_t>(std::floor(position));
    const auto upper = static_cast<std::size_t>(std::ceil(position));
    if (lower == upper)
        return values[lower];
    const double weight = position - static_cast<double>(lower);
    return values[lower] * (1.0 - weight) + values[upper] * weight;
}

inline std::array<double, 5> summarize(const std::vector<double>& values) {
    if (values.empty() || std::any_of(values.begin(), values.end(), [](double value) {
            return !std::isfinite(value) || value < 0.0;
        }))
        throw std::invalid_argument("statistics require finite non-negative samples");
    const double median = percentile(values, 0.5);
    std::vector<double> deviations;
    deviations.reserve(values.size());
    for (const double value : values)
        deviations.push_back(std::abs(value - median));
    return {median,
            percentile(values, 0.95),
            percentile(values, 0.99),
            *std::max_element(values.begin(), values.end()),
            percentile(deviations, 0.5)};
}

// Names point only to static enum-name literals. No per-frame strings or allocations.
struct FarFrameSample {
    const char* requested_mode = "unknown";
    const char* effective_mode = "unknown";
    const char* refusal = "Unknown";
    const char* submission_refusal = "Unknown";
    bool suppressed = false, coverage_settled = false;
    bool gns_compiled = false, active_regions = false;
    int water_cells_per_side = 0;
    std::optional<float> grass_density_scale;
    std::uint64_t content_identity = 0;
    const char* authority_kind = "fixture";
    std::uint64_t world_epoch = 0, committed_generation = 0, serving_committed_generation = 0;
    std::uint64_t serving_serial = 0, target_serial = 0, manifest_fingerprint = 0;
    bool latest_target_ready = false;
    bool captured = false, complete = false, advancement_occurred = false;
    bool ladder_water_available = false, horizon_refused = false;
    struct Tier {
        std::size_t wanted = 0, settled = 0, covering = 0, building = 0, stuck_building = 0;
        std::uint64_t oldest_building_age_frames = 0;
        std::size_t water_known_dry_tiles = 0, water_wet_tiles = 0;
        std::size_t request_rejected = 0, budget_evicted = 0;
        std::size_t dispatched = 0, completed = 0, uploaded = 0, rejected = 0;
    };
    std::array<Tier, 5> tiers{};
    int source_error = 0, capture_error = 0;
    // Keep measurement storage independent of renderer headers and resources.
    struct RefreshWork {
        std::uint64_t source_read_bytes = 0, source_copied_bytes = 0, source_decode_work = 0;
        std::uint64_t capture_work = 0, admission_work = 0, admission_height_observations = 0;
        double source_ms = 0;
        std::uint64_t admission_records = 0;
    };
    std::optional<RefreshWork> refresh_work;
    std::size_t generation_pending = 0, meshing_pending = 0, terrain_uploads_pending = 0;
    bool generation_outstanding = false, meshing_outstanding = false;
};

inline bool far_frame_settled(const FarFrameSample& sample) noexcept {
    return sample.coverage_settled && sample.generation_pending == 0 &&
           sample.meshing_pending == 0 && sample.terrain_uploads_pending == 0 &&
           !sample.generation_outstanding && !sample.meshing_outstanding;
}

// Multiple render calls can contribute to one measured tick (reload).
// Session includes wait and pump. Submission is part of the G-buffer.
struct FarRenderSample {
    double session_ms = 0, wait_ms = 0, pump_ms = 0, submit_ms = 0;
    std::uint64_t mdi_commands = 0, mdi_indices = 0;
};

struct FrameSample {
    std::uint64_t frame = 0;
    std::optional<double> wall;
    std::optional<double> cpu;
    std::optional<double> present;
    std::optional<double> gpu;
    std::optional<double> passSum;
    std::array<std::optional<double>, kPassCount> passes{};
    std::array<bool, kPassCount> issued{};
    // Static diagnostic literals only; no allocation during measured frames.
    const char* gpu_unavailable = "unsupported_or_unresolved";
    std::array<const char*, kPassCount> pass_unavailable{};
    FarFrameSample far_world;
    FarRenderSample far_render;
    Rendering::InstanceSubmissionStats instances{};
    double prop_submit_ms = 0;
};

// One bounded measured window. Refuse overflow instead of dropping a measured frame.
// Lookup checks the originating id before a delayed GPU result may attach to a slot.
class SampleRing {
public:
    explicit SampleRing(std::size_t capacity)
        : slots_(checked_capacity(capacity)) {}

private:
    static std::size_t checked_capacity(std::size_t capacity) {
        // At most 18000 fixed-size samples; check before vector allocation.
        if (capacity == 0 || capacity > kMaxFrames ||
            capacity > std::numeric_limits<std::size_t>::max() / sizeof(FrameSample))
            throw std::invalid_argument("measured window must contain 1..18000 frames");
        return capacity;
    }

public:
    FrameSample& append(std::uint64_t frame) {
        if (count_ == slots_.size())
            throw std::runtime_error("measured sample ring exhausted");
        if (count_ && frame != first_ + count_)
            throw std::invalid_argument("non-contiguous measured frame");
        if (!count_)
            first_ = frame;
        auto& slot = slots_[frame % slots_.size()];
        slot = {};
        slot.frame = frame;
        ++count_;
        return slot;
    }
    FrameSample& at(std::uint64_t frame) {
        if (frame < first_ || frame - first_ >= count_)
            throw std::out_of_range("GPU result has no originating frame");
        auto& slot = slots_[frame % slots_.size()];
        if (slot.frame != frame)
            throw std::out_of_range("GPU result would overwrite another frame");
        return slot;
    }
    std::size_t size() const {
        return count_;
    }
    std::uint64_t first() const {
        return first_;
    }

private:
    std::vector<FrameSample> slots_;
    std::uint64_t first_ = 0;
    std::size_t count_ = 0;
};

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

// Backends that report their timestamp counter width get wrap-aware pairs; others keep the
// non-wrapping rule.
template<class Backend>
inline constexpr bool kGpuBackendReportsCounterBits =
    requires(Backend& backend) { backend.counter_bits(); };

// Width to cache once at initialization: the backend's own width, or zero when it reports none.
template<class Backend>
inline unsigned gpu_timestamp_backend_counter_bits(Backend& backend) {
    if constexpr (kGpuBackendReportsCounterBits<Backend>)
        return static_cast<unsigned>(backend.counter_bits());
    else
        return 0;
}

// The pair rule every backend-driven timer uses, so no site subtracts raw timestamps itself.
template<class Backend>
inline std::optional<double>
gpu_timestamp_backend_pair_ms(std::uint64_t begin, std::uint64_t end, unsigned counter_bits) {
    if constexpr (kGpuBackendReportsCounterBits<Backend>)
        return gpu_timestamp_pair_ms(begin, end, counter_bits);
    else
        return gpu_timestamp_pair_ms(begin, end);
}

// A resolution-limited equal pass pair needs independent proof from its own frame.
// Keep whole-frame and legacy widthless classification strict; zero/zero is never a sample.
template<class Backend>
inline const char*
gpu_timestamp_unavailable_reason(std::uint64_t begin, std::uint64_t end, unsigned counter_bits) {
    if constexpr (kGpuBackendReportsCounterBits<Backend>) {
        if (counter_bits == 0 || counter_bits > 64)
            return "invalid_counter_width";
        const auto mask =
            counter_bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << counter_bits) - 1;
        if ((begin & ~mask) != 0 || (end & ~mask) != 0)
            return "timestamp_out_of_width";
    }
    if (begin == 0 && end == 0)
        return "zero_pair";
    if (begin == end)
        return "equal_pair_without_advancing_frame";
    return "reversed_pair";
}

template<class Backend>
inline std::optional<double> gpu_timestamp_backend_pass_ms(std::uint64_t begin,
                                                           std::uint64_t end,
                                                           unsigned counter_bits,
                                                           bool frame_advances) {
    const auto duration = gpu_timestamp_backend_pair_ms<Backend>(begin, end, counter_bits);
    if (duration)
        return duration;
    if (frame_advances && begin != 0 && begin == end &&
        std::string_view(gpu_timestamp_unavailable_reason<Backend>(begin, end, counter_bits)) ==
            "equal_pair_without_advancing_frame")
        return 0.0;
    return std::nullopt;
}

// Backends that can flush queued work before polling in-flight timestamps.
template<class Backend>
inline constexpr bool kGpuBackendSupportsFlush = requires(Backend& backend) { backend.flush(); };

// Separate opt-in queries leave the legacy timer ring and v2 reporting untouched.
// Poll before reuse. A late slot keeps its frame and issued flags but has no
// duration. Reload checkpoints defer in-flight segments in a bounded query pool
// and flush/wait within a bounded budget before retiring slots at reuse or drain.
template<class Backend>
class GpuQueryRing {
public:
    explicit GpuQueryRing(
        SampleRing& samples,
        Backend backend = {},
        std::chrono::milliseconds drain_wait_budget = std::chrono::milliseconds(2000))
        : samples_(samples)
        , backend_(std::move(backend))
        , drain_wait_budget_(drain_wait_budget) {}
    void initialize() {
        supported_ = backend_.supported();
        counter_bits_ = 0;
        checkpoint_banks_created_ = false;
        checkpoint_sequence_ = 0;
        for (auto& bank : checkpoint_banks_) {
            bank = {};
        }
        if (supported_) {
            counter_bits_ = gpu_timestamp_backend_counter_bits(backend_);
            for (auto& slot : slots_)
                backend_.create(slot.queries.data(), slot.queries.size());
        }
    }
    void begin_frame(std::uint64_t frame) {
        auto& slot = slots_[frame % slots_.size()];
        for (auto& pending : slots_)
            resolve(pending, &pending == &slot);
        discard_checkpoints(&slot);
        slot.frame = frame;
        slot.pending = false;
        slot.begun = {};
        slot.ended = {};
        slot.repeated = {};
        slot.accumulated = {};
        slot.accumulated_issued = {};
        slot.invalid = {};
        slot.equal_pair = {};
        active_ = &slot;
        if (supported_)
            backend_.stamp(slot.queries[0]);
    }
    void begin_pass(std::size_t pass) {
        if (active_) {
            active_->repeated.at(pass) =
                active_->repeated.at(pass) || active_->begun.at(pass) || active_->ended.at(pass);
            active_->begun.at(pass) = true;
            if (supported_)
                backend_.stamp(active_->queries.at(2 + pass * 2));
        }
    }
    void end_pass(std::size_t pass) {
        if (active_) {
            active_->repeated.at(pass) =
                active_->repeated.at(pass) || active_->ended.at(pass) || !active_->begun.at(pass);
            active_->ended.at(pass) = true;
            if (supported_)
                backend_.stamp(active_->queries.at(3 + pass * 2));
        }
    }
    // A reload action can render multiple complete passes inside one measured
    // frame. Resolve completed segments immediately, or defer still-in-flight
    // segments in a bounded checkpoint bank so subsequent renders use fresh
    // query handles rather than poisoning late passes as unresolved.
    void checkpoint_passes() {
        if (!active_)
            return;
        poll_checkpoints(active_, false);
        if (!has_segment_activity(*active_))
            return;
        if (!supported_ ||
            segment_ready(
                active_->queries.data() + 2, active_->begun, active_->ended, active_->repeated)) {
            accumulate_passes(*active_);
            return;
        }
        if constexpr (kGpuBackendSupportsFlush<Backend>) {
            backend_.flush();
            if (segment_ready(active_->queries.data() + 2,
                              active_->begun,
                              active_->ended,
                              active_->repeated)) {
                accumulate_passes(*active_);
                return;
            }
        }
        ensure_checkpoint_banks();
        CheckpointSegment* bank = acquire_checkpoint_bank();
        if (!bank) {
            bank = oldest_pending_checkpoint();
            if (bank) {
                wait_until_ready([&] {
                    return segment_ready(
                        bank->queries.data(), bank->begun, bank->ended, bank->repeated);
                });
                retire_checkpoint(*bank);
            }
        }
        if (!bank) {
            accumulate_passes(*active_);
            return;
        }
        swap_segment_storage(*active_, *bank);
        bank->owner = active_;
        bank->pending = true;
        bank->sequence = ++checkpoint_sequence_;
    }
    void end_frame() {
        if (!active_)
            return;
        if (supported_)
            backend_.stamp(active_->queries[1]);
        active_->pending = true;
        if (!supported_)
            resolve(*active_, true);
        active_ = nullptr;
    }
    void drain() {
        for (auto& slot : slots_)
            resolve(slot, true);
    }
    void shutdown() {
        drain();
        if (supported_) {
            for (auto& slot : slots_)
                backend_.destroy(slot.queries.data(), slot.queries.size());
            if (checkpoint_banks_created_) {
                for (auto& bank : checkpoint_banks_)
                    backend_.destroy(bank.queries.data(), bank.queries.size());
            }
        }
        supported_ = false;
        counter_bits_ = 0;
        checkpoint_banks_created_ = false;
        checkpoint_sequence_ = 0;
        for (auto& bank : checkpoint_banks_) {
            bank = {};
        }
    }

private:
    static constexpr std::size_t kCheckpointBankCount = 4;
    struct Slot {
        std::array<typename Backend::Query, 2 + 2 * kPassCount> queries{};
        std::array<bool, kPassCount> begun{};
        std::array<bool, kPassCount> ended{};
        std::array<bool, kPassCount> repeated{};
        std::array<double, kPassCount> accumulated{};
        std::array<bool, kPassCount> accumulated_issued{};
        std::array<const char*, kPassCount> invalid{};
        std::array<bool, kPassCount> equal_pair{};
        std::uint64_t frame = 0;
        bool pending = false;
    };
    struct CheckpointSegment {
        std::array<typename Backend::Query, 2 * kPassCount> queries{};
        std::array<bool, kPassCount> begun{};
        std::array<bool, kPassCount> ended{};
        std::array<bool, kPassCount> repeated{};
        Slot* owner = nullptr;
        std::uint64_t sequence = 0;
        bool pending = false;
    };
    static bool has_segment_activity(const Slot& slot) {
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            if (slot.begun[pass] || slot.ended[pass])
                return true;
        }
        return false;
    }
    static void swap_segment_storage(Slot& slot, CheckpointSegment& bank) {
        for (std::size_t i = 0; i < bank.queries.size(); ++i)
            std::swap(slot.queries[2 + i], bank.queries[i]);
        std::swap(slot.begun, bank.begun);
        std::swap(slot.ended, bank.ended);
        std::swap(slot.repeated, bank.repeated);
    }
    void ensure_checkpoint_banks() {
        if (checkpoint_banks_created_ || !supported_)
            return;
        for (auto& bank : checkpoint_banks_)
            backend_.create(bank.queries.data(), bank.queries.size());
        checkpoint_banks_created_ = true;
    }
    CheckpointSegment* acquire_checkpoint_bank() {
        for (auto& bank : checkpoint_banks_) {
            if (!bank.pending)
                return &bank;
        }
        return nullptr;
    }
    CheckpointSegment* oldest_pending_checkpoint() {
        CheckpointSegment* oldest = nullptr;
        for (auto& bank : checkpoint_banks_) {
            if (bank.pending && (!oldest || bank.sequence < oldest->sequence))
                oldest = &bank;
        }
        return oldest;
    }
    bool segment_ready(const typename Backend::Query* pass_queries,
                       const std::array<bool, kPassCount>& begun,
                       const std::array<bool, kPassCount>& ended,
                       const std::array<bool, kPassCount>& repeated) {
        if (!supported_)
            return true;
        bool all_ready = true;
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            if (begun[pass] && ended[pass] && !repeated[pass]) {
                const bool start_ready = backend_.available(pass_queries[pass * 2]);
                const bool end_ready = backend_.available(pass_queries[pass * 2 + 1]);
                if (!start_ready || !end_ready)
                    all_ready = false;
            }
        }
        return all_ready;
    }
    bool slot_passes_ready(const Slot& slot) {
        bool all_ready = true;
        for (const auto& bank : checkpoint_banks_) {
            if (bank.pending && bank.owner == &slot &&
                !segment_ready(bank.queries.data(), bank.begun, bank.ended, bank.repeated))
                all_ready = false;
        }
        if (!segment_ready(slot.queries.data() + 2, slot.begun, slot.ended, slot.repeated))
            all_ready = false;
        return all_ready;
    }
    bool slot_all_ready(const Slot& slot) {
        if (!supported_)
            return true;
        const bool end_ready = backend_.available(slot.queries[1]);
        const bool start_ready = backend_.available(slot.queries[0]);
        const bool passes_ready = slot_passes_ready(slot);
        return end_ready && start_ready && passes_ready;
    }
    template<class ReadyFn>
    bool wait_until_ready(ReadyFn&& ready) {
        if (ready())
            return true;
        if constexpr (!kGpuBackendSupportsFlush<Backend>) {
            return false;
        } else {
            backend_.flush();
            if (ready())
                return true;
            if (drain_wait_budget_.count() <= 0)
                return false;
            const auto deadline = std::chrono::steady_clock::now() + drain_wait_budget_;
            while (std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
                if (ready())
                    return true;
            }
            return ready();
        }
    }
    void retire_checkpoint(CheckpointSegment& bank) {
        if (!bank.pending || !bank.owner)
            return;
        Slot& owner = *bank.owner;
        swap_segment_storage(owner, bank);
        accumulate_passes(owner);
        swap_segment_storage(owner, bank);
        bank.owner = nullptr;
        bank.sequence = 0;
        bank.pending = false;
    }
    void poll_checkpoints(Slot* owner, bool force) {
        for (;;) {
            CheckpointSegment* next = nullptr;
            for (auto& bank : checkpoint_banks_) {
                if (!bank.pending || bank.owner != owner)
                    continue;
                if (!force &&
                    !segment_ready(bank.queries.data(), bank.begun, bank.ended, bank.repeated))
                    continue;
                if (!next || bank.sequence < next->sequence)
                    next = &bank;
            }
            if (!next)
                break;
            retire_checkpoint(*next);
        }
    }
    void discard_checkpoints(Slot* owner) {
        for (auto& bank : checkpoint_banks_) {
            if (bank.owner == owner) {
                bank.begun = {};
                bank.ended = {};
                bank.repeated = {};
                bank.owner = nullptr;
                bank.sequence = 0;
                bank.pending = false;
            }
        }
    }
    void resolve(Slot& slot, bool final_poll) {
        if (!slot.pending)
            return;
        if (final_poll && supported_)
            wait_until_ready([&] { return slot_all_ready(slot); });
        const bool ready = supported_ && backend_.available(slot.queries[1]) &&
                           backend_.available(slot.queries[0]);
        if (!final_poll && (!ready || !slot_passes_ready(slot))) {
            poll_checkpoints(&slot, false);
            return;
        }
        auto& sample = samples_.at(slot.frame);
        if (ready) {
            const auto frame_begin = backend_.result(slot.queries[0]);
            const auto frame_end = backend_.result(slot.queries[1]);
            sample.gpu =
                gpu_timestamp_backend_pair_ms<Backend>(frame_begin, frame_end, counter_bits_);
            sample.gpu_unavailable = sample.gpu ? nullptr
                                                : gpu_timestamp_unavailable_reason<Backend>(
                                                      frame_begin, frame_end, counter_bits_);
        }
        poll_checkpoints(&slot, true);
        accumulate_passes(slot);
        double sum = 0.0;
        bool complete = sample.gpu.has_value();
        for (std::size_t pass = 0; pass < slot.accumulated.size(); ++pass) {
            sample.issued[pass] = slot.accumulated_issued[pass];
            if (!sample.issued[pass])
                continue;
            if (!slot.invalid[pass] && slot.equal_pair[pass] && !sample.gpu)
                slot.invalid[pass] = "equal_pair_without_advancing_frame";
            sample.pass_unavailable[pass] = slot.invalid[pass];
            if (!slot.invalid[pass])
                sample.passes[pass] = slot.accumulated[pass];
            const auto& pass_sample = sample.passes[pass];
            complete = complete && pass_sample.has_value();
            if (pass < kSummedPassCount && pass_sample)
                sum += *pass_sample;
        }
        if (complete)
            sample.passSum = sum;
        slot.pending = false;
    }
    void accumulate_passes(Slot& slot) {
        for (std::size_t pass = 0; pass < slot.begun.size(); ++pass) {
            if (!slot.begun[pass] && !slot.ended[pass])
                continue;
            slot.accumulated_issued[pass] = true;
            if (slot.begun[pass] && slot.ended[pass] && !slot.repeated[pass]) {
                if (!supported_ || !backend_.available(slot.queries[2 + pass * 2]) ||
                    !backend_.available(slot.queries[3 + pass * 2])) {
                    if (!slot.invalid[pass])
                        slot.invalid[pass] = "unsupported_or_unresolved";
                    continue;
                }
                const auto begin = backend_.result(slot.queries[2 + pass * 2]);
                const auto end = backend_.result(slot.queries[3 + pass * 2]);
                // Checkpoints precede frame completion. Defer equal-pair approval until resolve.
                const auto duration =
                    gpu_timestamp_backend_pass_ms<Backend>(begin, end, counter_bits_, true);
                slot.equal_pair[pass] = slot.equal_pair[pass] || (duration && begin == end);
                if (duration) {
                    slot.accumulated[pass] += *duration;
                    if (!std::isfinite(slot.accumulated[pass]))
                        slot.invalid[pass] = "accumulated_non_finite";
                } else if (!slot.invalid[pass])
                    slot.invalid[pass] =
                        gpu_timestamp_unavailable_reason<Backend>(begin, end, counter_bits_);
            } else if (!slot.invalid[pass])
                slot.invalid[pass] = !slot.begun[pass] || !slot.ended[pass] ? "missing_endpoint"
                                                                            : "repeated_endpoint";
        }
        slot.begun = {};
        slot.ended = {};
        slot.repeated = {};
    }
    SampleRing& samples_;
    Backend backend_;
    std::chrono::milliseconds drain_wait_budget_{2000};
    unsigned counter_bits_ = 0;
    std::array<Slot, 8> slots_{};
    std::array<CheckpointSegment, kCheckpointBankCount> checkpoint_banks_{};
    std::uint64_t checkpoint_sequence_ = 0;
    Slot* active_ = nullptr;
    bool supported_ = false;
    bool checkpoint_banks_created_ = false;
};

struct CameraSample {
    std::array<double, 3> position{};
    double yaw = 0.0;
    double pitch = 0.0;
    bool operator==(const CameraSample&) const = default;
};

// Strict, ordered text manifest; no implicit defaults or ignored trailing fields.
// V1 advances one simulation tick per frame. V2 advances a script tick per frame;
// gameplay simulation pauses during menus, while the scripted camera keeps its clock.
struct Traversal {
    struct Action {
        int tick = 0;
        std::string name;
        std::array<double, 3> position{};
        double radius = 0.0;
    };
    std::string kind = "traversal";
    double duration = 0.0;
    int tickRate = 0;
    double speed = 0.0;
    std::uint32_t seed = 0;
    std::string preset;
    int presetRevision = 0;
    std::string presetIdentity;
    std::string contentIdentity;
    int expectedTicks = 0;
    std::vector<CameraSample> path;
    std::vector<int> pointTicks;
    std::vector<Action> actions;
    // Optional synchronous save and derived bake after the last measured edit.
    std::optional<int> commit_and_bake;
    // At most 18001 poses, allocated only after the tick bound is checked.
    std::vector<CameraSample> steps;

    static Traversal read(std::istream& in) {
        Traversal result;
        const auto key = [&](const char* expected) {
            std::string actual;
            if (!(in >> actual) || actual != expected)
                throw std::invalid_argument(std::string("traversal expected ") + expected);
        };
        std::string version;
        in >> version;
        const bool scripted = version == "luminumbra.traversal.v2";
        if (!scripted && version != "luminumbra.traversal.v1")
            throw std::invalid_argument("unsupported traversal version");
        if (scripted) {
            key("workload");
            in >> result.kind;
            if (result.kind != "cave" && result.kind != "edit" &&
                result.kind != "region_crossing" && result.kind != "save_load" &&
                result.kind != "menu_entry")
                throw std::invalid_argument("unsupported scripted workload");
        }
        key("duration_seconds");
        in >> result.duration;
        key("tick_rate");
        in >> result.tickRate;
        key("speed_mps");
        in >> result.speed;
        // Parse wide and reject signed/wrapped uint32 seeds.
        std::int64_t seedValue = -1;
        key("seed");
        in >> seedValue;
        key("preset");
        in >> result.preset;
        key("preset_revision");
        in >> result.presetRevision;
        key("preset_identity");
        in >> result.presetIdentity;
        key("content_identity");
        in >> result.contentIdentity;
        key("expected_ticks");
        in >> result.expectedTicks;
        key("cold_cache");
        std::string coldCache;
        in >> coldCache;
        key("points");
        int count = 0;
        in >> count;
        if (!in || count < 2 || count > 1024 ||
            (result.presetRevision < 6 || result.presetRevision > 9) ||
            result.presetIdentity.size() != 16 ||
            result.presetIdentity.find_first_not_of("0123456789abcdef") != std::string::npos ||
            result.contentIdentity.empty() || result.contentIdentity.size() > 20 ||
            result.contentIdentity.find_first_not_of("0123456789") != std::string::npos ||
            coldCache != "true" || seedValue < 0 || seedValue > UINT32_MAX ||
            result.tickRate != 30 || !std::isfinite(result.duration) || result.duration <= 0 ||
            !std::isfinite(result.speed) || result.speed <= 0 || result.expectedTicks < 1 ||
            result.expectedTicks > static_cast<int>(kMaxFrames) ||
            std::abs(result.duration * result.tickRate - result.expectedTicks) > 1e-9 ||
            result.preset.empty() ||
            result.preset.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") !=
                std::string::npos)
            throw std::invalid_argument("invalid traversal manifest");
        result.seed = static_cast<std::uint32_t>(seedValue);
        for (int i = 0; i < count; ++i) {
            CameraSample point;
            key("point");
            if (scripted) {
                int tick = -1;
                in >> tick;
                if (!in || tick < 0 || tick > result.expectedTicks ||
                    (i == 0 ? tick != 0 : tick <= result.pointTicks.back()))
                    throw std::invalid_argument("invalid camera key tick");
                result.pointTicks.push_back(tick);
            }
            in >> point.position[0] >> point.position[1] >> point.position[2] >> point.yaw >>
                point.pitch;
            if (!in || !std::isfinite(point.yaw) || !std::isfinite(point.pitch) ||
                std::abs(point.pitch) >= 90.0)
                throw std::invalid_argument("invalid traversal camera");
            for (const double coordinate : point.position)
                if (!std::isfinite(coordinate) || std::abs(coordinate) > 32000.0)
                    throw std::invalid_argument("traversal leaves qualified coordinates");
            if (!scripted && !result.path.empty() && distance(result.path.back(), point) <= 0.0)
                throw std::invalid_argument("zero-length traversal segment");
            result.path.push_back(point);
        }
        if (scripted) {
            if (result.pointTicks.back() != result.expectedTicks)
                throw std::invalid_argument("camera keys must cover every script tick");
            key("actions");
            int actionCount = -1;
            in >> actionCount;
            // Scripts contain at most 64 actions and 1024 camera keys.
            if (!in || actionCount < 0 || actionCount > 64)
                throw std::invalid_argument("invalid action count");
            for (int i = 0; i < actionCount; ++i) {
                Action action;
                key("action");
                in >> action.tick >> action.name >> action.position[0] >> action.position[1] >>
                    action.position[2] >> action.radius;
                const bool edit = action.name == "dig" || action.name == "fill";
                if (!in || action.tick < 0 || action.tick >= result.expectedTicks ||
                    (!result.actions.empty() && action.tick < result.actions.back().tick) ||
                    !std::isfinite(action.radius) ||
                    (edit ? action.radius <= 0 || action.radius > 16 : action.radius != 0))
                    throw std::invalid_argument("invalid scripted action");
                for (double coordinate : action.position)
                    if (!std::isfinite(coordinate) || std::abs(coordinate) > 32000 ||
                        (!edit && coordinate != 0))
                        throw std::invalid_argument("invalid action position");
                if (action.tick == 0 && (result.kind != "cave" || action.name != "dig"))
                    throw std::invalid_argument("only cave preparation runs at tick zero");
                result.actions.push_back(std::move(action));
            }
            std::vector<std::string> names;
            for (const auto& action : result.actions)
                names.push_back(action.name);
            const bool valid =
                (result.kind == "cave" && !names.empty() && result.actions.front().tick == 0 &&
                 std::all_of(result.actions.begin(),
                             result.actions.end(),
                             [](const Action& a) { return a.name == "dig"; })) ||
                (result.kind == "edit" && !names.empty() &&
                 std::all_of(
                     names.begin(),
                     names.end(),
                     [](const std::string& name) { return name == "dig" || name == "fill"; })) ||
                (result.kind == "region_crossing" && names.empty()) ||
                (result.kind == "save_load" &&
                 names == std::vector<std::string>{"save", "reload"}) ||
                (result.kind == "menu_entry" && names == std::vector<std::string>{"menu_open",
                                                                                  "settings_open",
                                                                                  "settings_close",
                                                                                  "menu_close",
                                                                                  "main_menu",
                                                                                  "enter_world"});
            if (!valid)
                throw std::invalid_argument("actions do not match workload");
            for (std::size_t i = 1; i < result.actions.size(); ++i)
                if (result.actions[i].tick != 0 &&
                    result.actions[i].tick <= result.actions[i - 1].tick)
                    throw std::invalid_argument("actions require distinct ticks");
        }
        std::string trailing;
        if (in >> trailing) {
            int tick = 0;
            if (trailing != "commit_and_bake" || (result.kind != "cave" && result.kind != "edit") ||
                !(in >> tick) || result.actions.back().tick <= 0 ||
                tick <= result.actions.back().tick || tick > result.expectedTicks || in >> trailing)
                throw std::invalid_argument("invalid traversal checkpoint");
            result.commit_and_bake = tick;
        }
        if (result.kind == "cave" && result.actions.back().tick && !result.commit_and_bake)
            throw std::invalid_argument("measured cave edit requires checkpoint");
        double length = 0.0;
        for (std::size_t i = 1; i < result.path.size(); ++i)
            length += distance(result.path[i - 1], result.path[i]);
        if (!scripted && length + 1e-9 < result.duration * result.speed)
            throw std::invalid_argument("traversal path shorter than duration times speed");
        if (scripted) {
            std::vector<CameraSample> expandedSteps;
            expandedSteps.reserve(static_cast<std::size_t>(result.expectedTicks) + 1);
            for (int tick = 0; tick <= result.expectedTicks; ++tick)
                expandedSteps.push_back(result.sample(tick));
            result.steps = std::move(expandedSteps);
        }
        return result;
    }
    CameraSample sample(int tick) const {
        if (tick < 0 || tick > expectedTicks)
            throw std::out_of_range("traversal tick outside manifest");
        if (!steps.empty())
            return steps[static_cast<std::size_t>(tick)];
        if (!pointTicks.empty()) {
            const auto upper = std::lower_bound(pointTicks.begin() + 1, pointTicks.end(), tick);
            const auto index = static_cast<std::size_t>(upper - pointTicks.begin());
            const double fraction = static_cast<double>(tick - pointTicks[index - 1]) /
                                    (pointTicks[index] - pointTicks[index - 1]);
            CameraSample result;
            for (std::size_t axis = 0; axis < 3; ++axis)
                result.position[axis] =
                    path[index - 1].position[axis] +
                    (path[index].position[axis] - path[index - 1].position[axis]) * fraction;
            result.yaw = path[index - 1].yaw + (path[index].yaw - path[index - 1].yaw) * fraction;
            result.pitch =
                path[index - 1].pitch + (path[index].pitch - path[index - 1].pitch) * fraction;
            return result;
        }
        double remaining = speed * static_cast<double>(tick) / tickRate;
        for (std::size_t i = 1; i < path.size(); ++i) {
            const double length = distance(path[i - 1], path[i]);
            if (remaining <= length || i + 1 == path.size()) {
                const double fraction = std::clamp(remaining / length, 0.0, 1.0);
                CameraSample result;
                for (std::size_t axis = 0; axis < 3; ++axis)
                    result.position[axis] = path[i - 1].position[axis] * (1.0 - fraction) +
                                            path[i].position[axis] * fraction;
                result.yaw = path[i - 1].yaw * (1.0 - fraction) + path[i].yaw * fraction;
                result.pitch = path[i - 1].pitch * (1.0 - fraction) + path[i].pitch * fraction;
                return result;
            }
            remaining -= length;
        }
        throw std::logic_error("empty traversal");
    }

private:
    static double distance(const CameraSample& a, const CameraSample& b) {
        double squared = 0.0;
        for (std::size_t axis = 0; axis < 3; ++axis)
            squared +=
                (a.position[axis] - b.position[axis]) * (a.position[axis] - b.position[axis]);
        return std::sqrt(squared);
    }
};
} // namespace Luminumbra::Client::Measurement
