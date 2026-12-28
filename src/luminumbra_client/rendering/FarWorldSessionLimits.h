#pragma once

#include "FarWorldRenderer.h"

namespace Luminumbra::Rendering {
// Required limits fail closed when absent. Rendering pools include serving
// and target data, CPU/GPU storage and queue overlap.
struct FarWorldSessionQualificationLimits {
    FarWorldExperimentalLimits rendering;
    // Leave memory empty here; SourceConfig supplies the admitted owning pool.
    World::FarWorldAuthorityProducer::Limits source;
    World::FarWorldAuthorityProducer::CaptureLimits capture;
    World::FarFrozenCaptureLimits sampling;
    World::FarFrozenCaptureWork::Counts transaction_samples;
    std::size_t tiles = 0;
    std::uint64_t planning_operations = 0, admission_operations = 0;
    std::uint64_t operations_per_pump = 0, refresh_ticks = 0, ticks_per_second = 0;
    std::uint32_t refresh_frames = 0;
    // Optional larger slice for initial benchmark warmup. Zero keeps the
    // ordinary per-frame allowance, including for injected test profiles.
    std::uint64_t warmup_operations_per_pump = 0;
    // Nonzero for interactive sessions. Synchronous fixtures can drive
    // exact operation counts and source failures with a synthetic clock.
    std::uint64_t live_ticks_per_pump = 0;
    // Operation limits of one admission pump during play, on top of its time
    // limit. Zero leaves them out. Loading and warmup never use them.
    std::uint64_t live_admission_work_per_pump = 0, live_admission_records_per_pump = 0;
    // Time limit of one pump behind the loading screen, on top of the warmup
    // operation slice. Zero leaves loading pumps bounded by operations alone.
    std::uint64_t loading_ticks_per_pump = 0;
    bool Complete() const noexcept;
};
// One operation can sample terrain, so an operation slice alone let a single
// loading frame run for 18 seconds (#2979).
inline constexpr std::uint64_t kFarWorldLoadingPumpMilliseconds = 50;
inline constexpr std::uint64_t kFarWorldLiveAdmissionWork = 1536;
inline constexpr std::uint64_t kFarWorldLiveAdmissionRecords = 16384;
// Saved worlds and calibration use the same immutable source and finite
// admission limits. The caller retains the monotone clock context.
inline FarWorldSessionQualificationLimits
FarWorldSessionLimits(std::uint64_t (*now)(const void*) noexcept,
                      const void* context = nullptr) noexcept {
    FarWorldSessionQualificationLimits limits;
    limits.rendering = FarWorldDevelopmentLimits();
    // Two frozen sets can coexist during a handoff. V1 alone retains just
    // over 502 MiB at the reference pose. Leave build and draw space in each
    // tier. These are pool limits, not eager allocations.
    constexpr std::uint64_t mib = 1024 * 1024;
    limits.rendering.budgets.bytes = {1152 * mib, 768 * mib, 512 * mib, 448 * mib, 512 * mib};
    // Dense cave surfaces at the reference pose need over two million
    // indices in V1. V3 can cross one million when water is appended.
    // Split the existing 16 MiB combined mesh allowance into 6 MiB of
    // 12-byte vertices and 10 MiB of 32-bit indices for these tiers.
    for (std::size_t tier = 0; tier < 3; ++tier) {
        auto& mesh = limits.rendering.residency.queues[tier].compilation.mesh;
        mesh.max_vertices = 512 * 1024;
        mesh.max_indices = 2560 * 1024;
    }
    // Index records are per resident/parked chunk, not per tile or window.
    limits.source = {
        World::FarWorldAuthorityProducer::kMaxIndexRecords, 4u * 1024u * 1024u, 300'000, {}};
    constexpr std::uint64_t aggregate_bytes = 8ull * 1024ull * 1024ull * 1024ull;
    // The initial radius-12 snapshot alone contains at least 1,875
    // regenerable records. Bound their validation separately from authority.
    limits.capture = {
        {512, 512, 8192, 8192, 64 * mib, aggregate_bytes, 128 * mib, aggregate_bytes, 131072},
        32'768,
        {now, context, 3'600'000}};
    limits.sampling = {1, 400'000, 20'000'000, 400'000, 64u * 1024u * 1024u};
    limits.transaction_samples = {64'000'000, 1'200'000'000, 80'000'000};
    limits.tiles = 512;
    limits.planning_operations = 32'000'000;
    limits.admission_operations = 1'000'000'000;
    limits.operations_per_pump = 32'768;
    // The reference cold capture needs about 236 million operations before
    // the first build. Leave room in 400 frames for streaming and GPU uploads.
    // Keep the smaller slice for play and every measured frame.
    limits.warmup_operations_per_pump = 1'048'576;
    limits.ticks_per_second = 1000;
    limits.live_ticks_per_pump = 2;
    limits.live_admission_work_per_pump = kFarWorldLiveAdmissionWork;
    limits.live_admission_records_per_pump = kFarWorldLiveAdmissionRecords;
    limits.loading_ticks_per_pump = kFarWorldLoadingPumpMilliseconds;
    limits.refresh_ticks = 3'600'000;
    limits.refresh_frames = 65'536;
    return limits;
}
} // namespace Luminumbra::Rendering
