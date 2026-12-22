#include "FarWorldRenderer.h"
#include "FarWorldHandoffRenderer.h"
#include "core/JobSystem.h"
#include "core/Log.h"
#include "luminumbra_client/rendering/FarTileVertex.h"
#include "luminumbra_client/rendering/FarVolumeBuildQueue.h"
#include "luminumbra_client/rendering/FarVolumeGpuBackend.h"
#include "luminumbra_client/rendering/FarVolumeResidency.h"
#include "luminumbra_client/rendering/FarWorldCaveSelection.h"
#include "luminumbra_client/rendering/FarWorldDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldOwnership.h"
#include "luminumbra_client/rendering/FarWorldSelection.h"
#include "luminumbra_client/rendering/FarWorldWaterMesh.h"
#include "world/FarTierTable.h"
#include "world/FarVolume.h"
#include "world/FarVolumeMemory.h"
#include "world/FarVolumeMesher.h"
#include "world/FarVolumeRuntime.h"
#include "world/FarVolumeTierMemory.h"
#include "world/FarVolumeTile.h"
#include "world/FarWantedSet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
using namespace World;

namespace {
// Round the camera once on a common binary grid. Rounding each (origin - eye)
// independently can give neighbouring tiles different low bits at the same
// border after the shader adds the local position. Binary32 holds 24 bits:
// X/Z reach 32768 m (outer radius plus a tile fits), Y reaches 131072 m
// (including the largest encodable vertical span). All decoded steps are
// multiples of these units. Only rasterisation and its CPU coverage mirror
// use this camera, with errors <= 1/1024 m horizontally and 1/256 m vertically.
std::array<double, 3> FarDrawCamera(const std::array<double, 3>& eye) noexcept {
    return {std::round(eye[0] * 512) / 512,
            std::round(eye[1] * 128) / 128,
            std::round(eye[2] * 512) / 512};
}
} // namespace

void FarWorldTerrainCoverage::Clear() noexcept {
    for (auto& tier : entries_)
        for (auto& entry : tier)
            entry = {};
}

void FarWorldTerrainCoverage::Begin(const std::array<double, 3>& camera) noexcept {
    Clear();
    camera_ = FarDrawCamera(camera);
}

void FarWorldTerrainCoverage::RecordSubmitted(const FarVolumeDrawRecord& record) noexcept {
    const auto& key = record.identity.key;
    if (key.tier == 0 || key.tier > World::kFarTierCount || record.terrain_indices == 0)
        return;
    const auto edge = World::kFarTierTable[key.tier - 1].tile_edge_meters;
    const auto offset_x = static_cast<double>(key.tx) * edge - camera_[0];
    const auto offset_z = static_cast<double>(key.tz) * edge - camera_[2];
    const auto distance_x = std::max({offset_x, -offset_x - edge, 0.0});
    const auto distance_z = std::max({offset_z, -offset_z - edge, 0.0});
    if (std::hypot(distance_x, distance_z) > record.horizontal_outer_clip_meters)
        return;
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(record.resource);
    entries_[key.tier - 1][Slot(key.tx, key.tz)] = {key,
                                                    record.request.span,
                                                    record.arrival,
                                                    record.horizontal_outer_clip_meters,
                                                    true,
                                                    allocation ? allocation->sun_tile() : nullptr};
}

bool FarWorldTerrainCoverage::UpdateSunTiles(SunTiles& tiles) const noexcept {
    bool changed = false;
    std::size_t slot = 0;
    for (const auto& tier : entries_) {
        for (const auto& entry : tier) {
            auto& origin = tiles.origins[slot];
            auto& heights = tiles.heights[slot];
            if (const auto& tile = entry.sun_tile) {
                if (origin != tile->origin_edge || heights != tile->columns) {
                    origin = tile->origin_edge;
                    heights = tile->columns;
                    changed = true;
                }
            } else if (origin[3] != 0) {
                origin = {};
                heights = {};
                changed = true;
            }
            ++slot;
        }
    }
    return changed;
}

bool FarWorldTerrainCoverage::Covers(const std::array<double, 3>& position) const noexcept {
    for (const auto coordinate : position)
        if (!std::isfinite(coordinate) ||
            std::abs(coordinate) > World::kFarVolumeExactCoordinateLimitMeters)
            return false;
    const std::array relative{
        position[0] - camera_[0], position[1] - camera_[1], position[2] - camera_[2]};
    // Coordinates are bounded before arithmetic. Match the fragment's squared
    // distance comparisons once per tree, without a square root per tier.
    const double horizontal_squared = relative[0] * relative[0] + relative[2] * relative[2];
    const double spatial_squared = horizontal_squared + relative[1] * relative[1];
    if (!std::isfinite(spatial_squared) ||
        spatial_squared < kFarWorldInnerRadiusMeters * kFarWorldInnerRadiusMeters)
        return false;
    for (std::size_t tier = 0; tier < World::kFarTierCount; ++tier) {
        const auto edge = World::kFarTierTable[tier].tile_edge_meters;
        const auto tile_x = static_cast<std::int64_t>(std::floor(position[0] / edge));
        const auto tile_z = static_cast<std::int64_t>(std::floor(position[2] / edge));
        const auto& entry = entries_[tier][Slot(tile_x, tile_z)];
        if (!entry.present || entry.key.tx != tile_x || entry.key.tz != tile_z ||
            position[1] < static_cast<double>(entry.span.min_y) ||
            position[1] > static_cast<double>(entry.span.max_y) || !(entry.outer_radius > 0) ||
            horizontal_squared > entry.outer_radius * entry.outer_radius)
            continue;
        const std::array local{
            static_cast<float>(position[0] - static_cast<double>(tile_x) * edge),
            static_cast<float>(position[1] - static_cast<double>(entry.span.min_y)),
            static_cast<float>(position[2] - static_cast<double>(tile_z) * edge)};
        if (!FarWorldArrivalReplaces(entry.arrival,
                                     static_cast<float>(edge),
                                     local,
                                     entry.span.min_y,
                                     relative[0],
                                     relative[2]))
            return true;
    }
    return false;
}

std::size_t FarWorldTerrainCoverage::Slot(std::int64_t tile_x, std::int64_t tile_z) noexcept {
    return static_cast<std::size_t>((static_cast<std::uint64_t>(tile_x) & 7u) +
                                    8u * (static_cast<std::uint64_t>(tile_z) & 7u));
}

FarWorldSelection SelectFarWorld(FarWorldMode requested,
                                 FarWorldPurpose purpose,
                                 FarWorldRefusal prerequisite,
                                 bool enabled) noexcept {
    FarWorldSelection result;
    result.requested = requested;
    if (requested == FarWorldMode::Ladder) {
        result.refusal = prerequisite;
        if (prerequisite == FarWorldRefusal::None)
            result.effective = FarWorldMode::Ladder;
    }
    if (purpose != FarWorldPurpose::World) {
        result.effective = FarWorldMode::Legacy;
        result.refusal = purpose == FarWorldPurpose::Preview ? FarWorldRefusal::PreviewOverride
                                                             : FarWorldRefusal::OffscreenSuppressed;
    }
    result.advance = enabled && purpose != FarWorldPurpose::OffscreenPreview;
    result.submit = result.advance;
    return result;
}

FarWorldSubmitStats SubmitSelectedFarWorld(const FarWorldSelection& selection,
                                           const FarWorldLegacySubmitFn& legacy,
                                           const FarWorldSubmitFn& ladder,
                                           const FarWorldPrepareDraw& prepare) {
    if (!selection.submit)
        return {};
    if (selection.effective == FarWorldMode::Legacy)
        return legacy ? legacy() : FarWorldSubmitStats{};
    return ladder ? ladder(prepare) : FarWorldSubmitStats{};
}

namespace {
// A wanted scan is at most 8 cells per axis per tier: R/E <= 2+1/32,
// plus the two tangent guards. This also bounds ComputeFarWantedSet's vector.
static_assert([] {
    for (const auto& tier : kFarTierTable)
        if (2u * (tier.outer_radius_meters + tier.brick_edge_meters) >= 5u * tier.tile_edge_meters)
            return false;
    return kFarTierCount * 8u * 8u <= 512u;
}());
bool CompleteQueue(const FarVolumeQueueLimits& queue) noexcept {
    const auto& compilation = queue.compilation;
    return queue.descriptor_slots > 0 && queue.descriptor_slots <= 512 && queue.result_slots > 0 &&
           queue.result_slots <= 512 && compilation.authority.max_height_samples > 0 &&
           compilation.authority.max_density_samples > 0 &&
           compilation.generation.max_candidate_bricks > 0 &&
           compilation.generation.max_surface_bricks > 0 && compilation.mesh.max_cells > 0 &&
           compilation.mesh.max_sample_evaluations > 0 && compilation.mesh.max_vertices > 0 &&
           compilation.mesh.max_indices > 0 && queue.max_converted_bytes > 0;
}
} // namespace

bool FarWorldExperimentalLimits::Complete() const noexcept {
    if (!frame.builds || !frame.uploads || !frame.upload_bytes || !max_fixture_bytes ||
        !build_headroom_bytes || !std::isfinite(spans.min_y) || !std::isfinite(spans.max_y) ||
        !std::isfinite(spans.max_extent_meters) || spans.min_y >= spans.max_y ||
        spans.max_extent_meters <= 0 || max_fixture_bytes > 256ull * 1024 * 1024 ||
        frame.builds > 512 || frame.uploads > 512 ||
        frame.upload_bytes == std::numeric_limits<std::uint64_t>::max())
        return false;
    for (std::size_t i = 0; i < kFarTierCount; ++i) {
        if (!budgets.bytes[i] || budgets.bytes[i] == std::numeric_limits<std::uint64_t>::max() ||
            !residency.entry_slots[i] || residency.entry_slots[i] > 512 ||
            residency.entry_slots[i] > residency.queues[i].descriptor_slots ||
            !CompleteQueue(residency.queues[i]))
            return false;
    }
    return true;
}

FarWorldExperimentalLimits FarWorldDevelopmentLimits() noexcept {
    // Combined terrain and water peaks at (0, 0) in the four budget worlds.
    // Keep the existing floors and the count budget's 10% margin per tier.
    // See docs/far-volume-meshing.md and the FarMeshCapacity detector.
    constexpr auto mesh_limits = [](std::size_t vertices, std::size_t indices) {
        return FarVolumeMeshLimits{1'048'576,
                                   3'000'000,
                                   std::max<std::size_t>(300'000, vertices + vertices / 10),
                                   std::max<std::size_t>(1'000'000, indices + indices / 10)};
    };
    constexpr std::array meshes{mesh_limits(369'912, 2'161'590),
                                mesh_limits(319'139, 1'834'884),
                                mesh_limits(199'997, 1'048'278),
                                mesh_limits(36'291, 139'098),
                                mesh_limits(40'899, 148'254)};
    constexpr std::uint64_t upload_bytes = 16ULL * 1024 * 1024;
    static_assert(meshes.size() == kFarTierCount);
    static_assert(std::all_of(meshes.begin(), meshes.end(), [](const auto& mesh) {
        return mesh.max_vertices * sizeof(FarTileVertex) +
                   mesh.max_indices * sizeof(std::uint32_t) <=
               upload_bytes;
    }));
    FarWorldExperimentalLimits limits;
    limits.budgets.bytes.fill(256ull * 1024 * 1024);
    limits.residency.entry_slots.fill(64);
    for (std::size_t i = 0; i < meshes.size(); ++i)
        limits.residency.queues[i] = {
            64, 2, {{131ULL * 131, 20'000'000}, {131'072, 16'384}, meshes[i]}, upload_bytes};
    limits.frame = {2, 2, upload_bytes};
    limits.spans = {-8192, 8192, 2048};
    limits.max_fixture_bytes = 8ULL * 1024 * 1024;
    limits.build_headroom_bytes = 64ULL * 1024 * 1024;
    return limits;
}

FarWorldRenderer::FarWorldRenderer(FarWorldMode requested)
    : requested_(requested) {}
FarWorldRenderer::~FarWorldRenderer() {
    try {
        Shutdown();
    } catch (...) {
        std::terminate();
    }
}
void FarWorldRenderer::CheckOwner() const {
    if (std::this_thread::get_id() != owner_ || submitting_)
        throw std::logic_error("FarWorldRenderer owner-thread/re-entry violation");
}
void FarWorldRenderer::SetRequested(FarWorldMode requested) {
    CheckOwner();
    if (requested_ == requested)
        return;
    Drain();
    requested_ = requested;
}
void FarWorldRenderer::SetRequestedCavePolicy(std::optional<FarCaveMode> requested) {
    CheckOwner();
    if (requested && *requested != FarCaveMode::BandLimited &&
        *requested != FarCaveMode::BoxFiltered)
        requested.reset();
    if (requested_caves_ == requested)
        return;
    if (requested_ == FarWorldMode::Ladder)
        Drain();
    requested_caves_ = requested;
}
void FarWorldRenderer::InstallBackend(std::unique_ptr<FarVolumeGpuDriver> driver) {
    CheckOwner();
    Drain();
    driver_ = std::move(driver);
}
FarWorldRefusal
FarWorldRenderer::BindFixture(JobSystem& jobs,
                              std::shared_ptr<const FarWorldPristineFixture> fixture,
                              std::uint64_t world_epoch,
                              std::uint64_t bake_generation,
                              const FarWorldExperimentalLimits& limits) {
    CheckOwner();
    Drain();
    if (requested_ == FarWorldMode::Ladder && !requested_caves_)
        return refusal_ = FarWorldRefusal::InvalidCavePolicy;
    if (!limits.Complete())
        return refusal_ = FarWorldRefusal::MissingLimits;
    if (!fixture || !world_epoch || !fixture->content_identity() ||
        (fixture->caves() != FarCaveMode::BandLimited &&
         fixture->caves() != FarCaveMode::BoxFiltered) ||
        (fixture->numeric() != FarVolumeNumericProfile::RawFloat &&
         fixture->numeric() != FarVolumeNumericProfile::LegacySigned16))
        return refusal_ = FarWorldRefusal::ImmutableAuthorityUnavailable;
    if (requested_ == FarWorldMode::Ladder && fixture->caves() != requested_caves_)
        return refusal_ = FarWorldRefusal::CavePolicyMismatch;
    if (requested_ == FarWorldMode::Ladder &&
        fixture->WaterCapability() != FarWorldWaterCapability::ExplicitlyDry &&
        fixture->WaterCapability() != FarWorldWaterCapability::Wet)
        return refusal_ = FarWorldRefusal::WaterUnavailable;
    if (!driver_ || !driver_->ValidContext())
        return refusal_ = FarWorldRefusal::BackendUnavailable;
    if (fixture->owned_bytes() > limits.max_fixture_bytes)
        return refusal_ = FarWorldRefusal::AdmissionFailed;
    try {
        // The tier-table scan bound above guarantees no per-frame buffer growth.
        static_assert(kFarTierCount * 8u * 8u <= kScratchSlots);
        wanted_.reserve(kScratchSlots);
        memory_ = std::make_unique<FarVolumeTierMemory>(limits.budgets);
        integration_charge_.emplace(*memory_->Pool(kFarTierCount));
        // Fixed ledgers, transactional copies, ordering/wanted scratch, owner
        // objects and the immutable fixture are charged in addition to residency.
        const auto bytes = sizeof(*this) + sizeof(FarVolumeResidency) +
                           sizeof(FarVolumeTierMemory) + wanted_.capacity() * sizeof(FarTileKey) +
                           fixture->owned_bytes();
        if (!integration_charge_->TryCharge(bytes))
            throw std::bad_alloc();
        residency_ = std::make_unique<FarVolumeResidency>(jobs, *memory_, limits.residency);
        fixture_ = std::move(fixture);
        limits_ = limits;
        world_epoch_ = world_epoch;
        bake_generation_ = bake_generation;
        stopping_ = false;
        return refusal_ = FarWorldRefusal::None;
    } catch (const std::bad_alloc&) {
        Drain();
        return refusal_ = FarWorldRefusal::AdmissionFailed;
    } catch (...) {
        Drain();
        throw;
    }
}
FarWorldRefusal FarWorldRenderer::BindSession(JobSystem& jobs,
                                              std::uint64_t epoch,
                                              FarCaveMode caves,
                                              FarVolumeNumericProfile numeric,
                                              const FarWorldExperimentalLimits& limits) {
    CheckOwner();
    Drain();
    if (!requested_caves_) {
        return refusal_ = FarWorldRefusal::InvalidCavePolicy;
    }
    if (!limits.Complete()) {
        return refusal_ = FarWorldRefusal::MissingLimits;
    }
    if (!epoch || (numeric != FarVolumeNumericProfile::RawFloat &&
                   numeric != FarVolumeNumericProfile::LegacySigned16)) {
        return refusal_ = FarWorldRefusal::InvalidRequests;
    }
    if (caves != FarCaveMode::BandLimited && caves != FarCaveMode::BoxFiltered) {
        return refusal_ = FarWorldRefusal::InvalidCavePolicy;
    }
    if (caves != *requested_caves_) {
        return refusal_ = FarWorldRefusal::CavePolicyMismatch;
    }
    if (!driver_ || !driver_->ValidContext()) {
        return refusal_ = FarWorldRefusal::BackendUnavailable;
    }
    if (limits.budgets.bytes.back() <
        sizeof(*this) + sizeof(FarWorldHandoffRenderer) + sizeof(FarVolumeHandoff)) {
        return refusal_ = FarWorldRefusal::AdmissionFailed;
    }
    try {
        session_ = std::make_unique<FarWorldHandoffRenderer>();
        session_->InstallBackend(std::move(driver_));
        if (!session_->Bind(jobs, epoch, caves, numeric, limits.budgets, limits.residency)) {
            Drain();
            return refusal_ = FarWorldRefusal::AdmissionFailed;
        }
        integration_charge_.emplace(*session_->MemoryPool(kFarTierCount));
        if (!integration_charge_->TryCharge(sizeof(*this))) {
            Drain();
            return refusal_ = FarWorldRefusal::AdmissionFailed;
        }
        limits_ = limits;
        world_epoch_ = epoch;
        session_caves_ = caves;
        session_numeric_ = numeric;
        stopping_ = false;
        // The binding has no eligible immutable target until staging succeeds.
        refusal_ = FarWorldRefusal::ImmutableAuthorityUnavailable;
        return FarWorldRefusal::None;
    } catch (const std::bad_alloc&) {
        Drain();
        return refusal_ = FarWorldRefusal::AdmissionFailed;
    }
}
bool FarWorldRenderer::StageSessionTarget(const FarWorldAuthorityProducer& producer,
                                          const Systems::SHIELD_WorldSystem& world,
                                          std::span<const FarSessionHandoffTile> tiles,
                                          const FarWorldAuthorityProducer::FrozenPolicy& policy,
                                          const FarFrozenCaptureLimits& limits,
                                          const FarFrozenCaptureWork::Counts& samples) {
    CheckOwner();
    if (!session_) {
        refusal_ = FarWorldRefusal::InvalidRequests;
        return false;
    }
    const bool accepted =
        session_->StageSessionTarget(producer, world, tiles, policy, limits, samples);
    refusal_ = session_->AdmissionRefusal();
    return accepted;
}
FarHandoffAdmissionStatus FarWorldRenderer::StartSessionTarget(
    const std::shared_ptr<FarWorldAuthorityProducer>& producer,
    const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
    std::span<const FarSessionHandoffTile> tiles,
    const FarWorldAuthorityProducer::FrozenPolicy& policy,
    const FarFrozenCaptureLimits& limits,
    const FarFrozenCaptureWork::Counts& samples) {
    CheckOwner();
    if (requested_ != FarWorldMode::Ladder || !session_ || stopping_)
        return FarHandoffAdmissionStatus::NotApplicable;
    const auto result =
        session_->StartSessionTarget(producer, world, tiles, policy, limits, samples);
    refusal_ = result == FarHandoffAdmissionStatus::Refused ? session_->AdmissionRefusal()
               : session_->Diagnostic().state.target_serial != 0
                   ? FarWorldRefusal::None
                   : FarWorldRefusal::ImmutableAuthorityUnavailable;
    return result;
}
std::shared_ptr<FarVolumeMemoryPool> FarWorldRenderer::SessionMemoryPool(std::size_t tier) const {
    CheckOwner();
    return session_ ? session_->MemoryPool(tier) : nullptr;
}
FarWorldAuthorityProducer::FrozenResult FarWorldRenderer::SessionCaptureFailure() const {
    CheckOwner();
    return session_ ? session_->SessionCaptureFailure() : FarWorldAuthorityProducer::FrozenResult{};
}
FarWorldRefusal FarWorldRenderer::SessionAdmissionRefusal() const {
    CheckOwner();
    return session_ ? session_->AdmissionRefusal() : FarWorldRefusal::ImmutableAuthorityUnavailable;
}
void FarWorldRenderer::SetSessionRefresh(FarWorldRefusal refusal,
                                         const FarWorldAuthorityProducer::FrozenResult& failure,
                                         const FarWorldRefreshWork& work) {
    CheckOwner();
    if (session_) {
        refresh_refusal_ = refusal;
        refresh_failure_ = failure;
        refresh_work_ = work;
    }
}
FarHandoffAdmissionPump FarWorldRenderer::PumpAdmission(std::uint64_t budget) {
    CheckOwner();
    if (requested_ != FarWorldMode::Ladder || !session_ || stopping_)
        return {};
    const auto result = session_->PumpAdmission(budget);
    if (result.status != FarHandoffAdmissionStatus::Pending &&
        result.status != FarHandoffAdmissionStatus::Idle) {
        refusal_ = session_->AdmissionRefusal();
    }
    return result;
}
FarHandoffAdmissionStatus FarWorldRenderer::CancelAdmission() {
    CheckOwner();
    if (requested_ != FarWorldMode::Ladder || !session_ || stopping_)
        return FarHandoffAdmissionStatus::NotApplicable;
    const auto result = session_->CancelAdmission();
    refusal_ = session_->Diagnostic().state.target_serial != 0
                   ? FarWorldRefusal::None
                   : FarWorldRefusal::ImmutableAuthorityUnavailable;
    return result;
}
FarHandoffAdmissionStatus FarWorldRenderer::AdmissionStatus() const {
    CheckOwner();
    return requested_ == FarWorldMode::Ladder && session_ && !stopping_
               ? session_->AdmissionStatus()
               : FarHandoffAdmissionStatus::NotApplicable;
}
std::size_t FarWorldRenderer::RetireIdleHistory() {
    CheckOwner();
    return requested_ == FarWorldMode::Ladder && session_ ? session_->RetireIdleHistory() : 0;
}
const FarWorldHandoffDiagnosticSnapshot* FarWorldRenderer::SessionDiagnostic() const {
    CheckOwner();
    return session_ ? &session_->Diagnostic() : nullptr;
}
void FarWorldRenderer::BeginLiveOwnership(std::uint64_t frame, std::size_t limit) {
    CheckOwner();
    terrain_coverage_.Clear();
    if (session_) {
        session_->BeginLiveOwnership(frame, limit);
    } else {
        ownership_.Begin(frame, limit);
    }
}
bool FarWorldRenderer::AddLiveUpload(const FarWorldLiveUpload& upload) {
    CheckOwner();
    return session_ ? session_->AddLiveUpload(upload) : ownership_.Add(upload);
}
bool FarWorldRenderer::FinishLiveOwnership() {
    CheckOwner();
    return session_ ? session_->FinishLiveOwnership() : ownership_.Finish();
}
const FarWorldOwnership& FarWorldRenderer::LiveOwnership() const noexcept {
    return session_ ? session_->LiveOwnership() : ownership_;
}
FarWorldSelection FarWorldRenderer::Selection(FarWorldPurpose purpose,
                                              bool enabled) const noexcept {
    auto prerequisite = refusal_;
    if (refresh_refusal_ != FarWorldRefusal::None &&
        (prerequisite == FarWorldRefusal::None ||
         prerequisite == FarWorldRefusal::ImmutableAuthorityUnavailable))
        prerequisite = refresh_refusal_;
    if (requested_ == FarWorldMode::Ladder && !requested_caves_)
        prerequisite = FarWorldRefusal::InvalidCavePolicy;
    if (prerequisite == FarWorldRefusal::None &&
        !(session_ ? session_->BackendAvailable() : driver_ && driver_->ValidContext()))
        prerequisite = FarWorldRefusal::BackendUnavailable;
    auto selection = SelectFarWorld(requested_, purpose, prerequisite, enabled);
    // Explicit Legacy still reports admission failures from a bound session.
    // Preview purposes retain their own selection refusals.
    if (session_ && purpose == FarWorldPurpose::World) {
        selection.refusal = prerequisite;
    }
    return selection;
}

FarWorldCavePolicy FarWorldRenderer::CavePolicy(const FarWorldSelection& selection) const noexcept {
    return SelectFarWorldCavePolicy(
        requested_caves_, fixture_ ? std::optional(fixture_->caves()) : session_caves_, selection);
}

FarVolumeAuthorityProducer FarWorldRenderer::Producer() const {
    // Captures only the owned immutable fixture. No world pointer or owner-thread
    // callback is reachable from the asynchronous authority.
    return [fixture = fixture_](const FarVolumeWantedRequest&, FarVolumeMemoryPool&) {
        return FarVolumeAuthority{
            fixture->content_identity(),
            fixture->caves(),
            fixture->numeric(),
            [fixture](std::int64_t x, std::int64_t z) { return fixture->Height(x, z); },
            [fixture](const FarVolumePosition& p, float h, std::uint32_t s, FarCaveMode caves) {
                return fixture->Sample(p, h, s, caves);
            }};
    };
}

FarWorldRefusal FarWorldRenderer::MakeRequests(const std::array<double, 3>& camera,
                                               std::span<const FarVolumeCoverageSpan> extensions,
                                               std::size_t& count) {
    wanted_.clear();
    if (extensions.size() > 16 || !std::isfinite(camera[1]) ||
        std::abs(camera[1]) > kFarWantedCameraLimitMeters)
        return FarWorldRefusal::SpanRejected;
    if (ComputeFarWantedSet(camera[0], camera[2], wanted_) != FarWantedError::None ||
        wanted_.size() > kScratchSlots)
        return FarWorldRefusal::SpanRejected;
    count = 0;
    for (const auto& key : wanted_) {
        const auto outcome =
            ExtendLedger(key, static_cast<float>(camera[1]), extensions, requests_[count]);
        if (outcome != FarWorldRefusal::None)
            return outcome;
        ++count;
    }
    return FarWorldRefusal::None;
}

FarWorldRefusal FarWorldRenderer::ExtendLedger(const FarTileKey& key,
                                               float camera_y,
                                               std::span<const FarVolumeCoverageSpan> extensions,
                                               FarVolumeWantedRequest& request) const {
    const auto old = std::find_if(ledgers_.begin(), ledgers_.end(), [&key](const auto& l) {
        return l.accepted && l.accepted->identity.key == key;
    });
    FarVolumeSpanLedger span;
    if (old != ledgers_.end())
        span = old->span;
    else if (!span.Reset(key))
        return FarWorldRefusal::SpanRejected;
    const auto previous_generation = span.generation();
    if (!span.Extend({camera_y, camera_y}, limits_.spans))
        return FarWorldRefusal::SpanRejected;
    for (const auto& extension : extensions)
        if (!span.Extend(extension, limits_.spans))
            return FarWorldRefusal::SpanRejected;
    const auto water_bound = fixture_->WaterBound(key);
    if (!water_bound)
        return FarWorldRefusal::WaterUnavailable;
    if (!ValidFarWorldWaterBound(*water_bound) ||
        (!water_bound->known_dry &&
         !span.Extend({water_bound->min_y, water_bound->max_y}, limits_.spans)))
        return FarWorldRefusal::WaterSpanRefused;
    const auto intent = span.Intent();
    if (!intent)
        return FarWorldRefusal::SpanRejected;
    const auto growth = span.generation() - previous_generation;
    std::uint64_t generation = 0;
    auto headroom = limits_.build_headroom_bytes;
    if (old != ledgers_.end()) {
        const auto& accepted = old->accepted;
        if (!accepted)
            return FarWorldRefusal::InvalidRequests;
        generation = accepted->identity.span_generation;
        if (growth == 0)
            headroom = accepted->build_headroom_bytes;
    }
    if (growth > std::numeric_limits<std::uint64_t>::max() - generation)
        return FarWorldRefusal::SpanRejected;
    request = {{world_epoch_,
                fixture_->content_identity(),
                static_cast<std::uint8_t>(fixture_->caves()),
                key,
                bake_generation_,
                generation + growth},
               *intent,
               headroom,
               fixture_,
               water_bound};
    return FarWorldRefusal::None;
}

bool FarWorldRenderer::ValidRequest(const FarVolumeWantedRequest& request,
                                    FarVolumeSpanLedger& span) const {
    if (request.identity.world_epoch != world_epoch_ ||
        request.identity.content_hash != fixture_->content_identity() ||
        request.identity.cave_policy != static_cast<std::uint8_t>(fixture_->caves()) ||
        request.identity.bake_generation != bake_generation_ ||
        request.build_headroom_bytes > limits_.build_headroom_bytes)
        return false;
    const auto water_bound = fixture_->WaterBound(request.identity.key);
    if (!water_bound || !ValidFarWorldWaterBound(*water_bound) || request.water != fixture_ ||
        request.water_bound != water_bound ||
        (!water_bound->known_dry &&
         (!request.intent.extra_span || request.intent.extra_span->min_y > water_bound->min_y ||
          request.intent.extra_span->max_y < water_bound->max_y)))
        return false;
    return span.Reset(request.identity.key) &&
           (!request.intent.extra_span || span.Extend(*request.intent.extra_span, limits_.spans)) &&
           span.Intent() == request.intent;
}

FarWorldRefusal
FarWorldRenderer::ValidateAndRecordRequests(std::span<const FarVolumeWantedRequest> requests) {
    // Both entry points stage the complete manifest here. Residency validates
    // its capacities/duplicates before mutation; history commits only after
    // ReplaceWanted succeeds. Fixed staging storage is charged at binding.
    pending_ledgers_ = ledgers_;
    for (const auto& request : requests) {
        FarVolumeSpanLedger span;
        if (!ValidRequest(request, span))
            return FarWorldRefusal::InvalidRequests;
        auto slot =
            std::find_if(pending_ledgers_.begin(), pending_ledgers_.end(), [&](const auto& l) {
                return l.accepted && l.accepted->identity.key == request.identity.key;
            });
        if (slot != pending_ledgers_.end()) {
            const auto& accepted = slot->accepted;
            if (!accepted)
                return FarWorldRefusal::InvalidRequests;
            const auto& old = *accepted;
            if (request.identity.span_generation < old.identity.span_generation ||
                (request.identity == old.identity &&
                 (request.intent != old.intent ||
                  request.build_headroom_bytes != old.build_headroom_bytes)))
                return FarWorldRefusal::InvalidRequests;
            if (old.intent.extra_span &&
                (!request.intent.extra_span ||
                 request.intent.extra_span->min_y > old.intent.extra_span->min_y ||
                 request.intent.extra_span->max_y < old.intent.extra_span->max_y))
                return FarWorldRefusal::SpanRejected;
        } else {
            slot = std::find_if(pending_ledgers_.begin(),
                                pending_ledgers_.end(),
                                [](const auto& l) { return !l.accepted; });
            if (slot == pending_ledgers_.end())
                return FarWorldRefusal::SpanHistoryExhausted;
        }
        *slot = {request, span};
    }
    return FarWorldRefusal::None;
}

void FarWorldRenderer::SetCameraHeading(double view_x, double view_z, double delta_seconds) {
    CheckOwner();
    camera_view_x_ = view_x;
    camera_view_z_ = view_z;
    if (std::isfinite(delta_seconds) && delta_seconds > 0.0) {
        pending_seconds_ =
            std::min(std::numeric_limits<double>::max(), pending_seconds_ + delta_seconds);
    }
}

bool FarWorldRenderer::PrepareFrame(std::uint64_t frame,
                                    const std::array<double, 3>& camera,
                                    std::span<const FarVolumeCoverageSpan> extensions) {
    CheckOwner();
    const auto motion = motion_smoother_.Update(
        camera[0], camera[2], camera_view_x_, camera_view_z_, pending_seconds_);
    pending_seconds_ = 0.0;
    if (session_) {
        if (stopping_ || !extensions.empty() ||
            Selection(FarWorldPurpose::World).effective != FarWorldMode::Ladder ||
            (advanced_frame_ && frame <= *advanced_frame_)) {
            return false;
        }
        auto frame_limits = limits_.frame;
        frame_limits.motion = motion;
        if (!session_->AdvanceFrame(frame, camera, frame_limits)) {
            return false;
        }
        advanced_frame_ = frame;
        last_frame_ = session_->Diagnostic().upload;
        return true;
    }
    if (!residency_ || Selection(FarWorldPurpose::World).effective != FarWorldMode::Ladder)
        return false;
    if (advanced_frame_ && frame <= *advanced_frame_)
        return false;
    std::size_t count = 0;
    try {
        const auto outcome = MakeRequests(camera, extensions, count);
        if (outcome != FarWorldRefusal::None) {
            refusal_ = outcome;
            return false;
        }
    } catch (const std::bad_alloc&) {
        refusal_ = FarWorldRefusal::AdmissionFailed;
        return false;
    }
    frame_motion_ = motion;
    return AdvanceFrame(frame, camera, std::span(requests_.data(), count));
}

bool FarWorldRenderer::AdvanceFrame(std::uint64_t frame,
                                    const std::array<double, 3>& camera,
                                    std::span<const FarVolumeWantedRequest> requests) {
    CheckOwner();
    auto frame_limits = limits_.frame;
    frame_limits.motion = std::exchange(frame_motion_, World::FarCameraMotion{});
    if (!residency_ || stopping_ ||
        Selection(FarWorldPurpose::World).effective != FarWorldMode::Ladder ||
        (advanced_frame_ && frame <= *advanced_frame_))
        return false;
    advanced_frame_ = frame;
    terrain_coverage_.Clear();
    for (auto& tier : diagnostic_tiers_) {
        tier.resident.submitted_water_indices = 0;
        tier.draws = 0;
        tier.indices = 0;
        tier.draw_refusals = 0;
    }
    submission_refusal_ = FarWorldSubmissionRefusal::None;
    if (requests.size() > kScratchSlots || !std::all_of(camera.begin(), camera.end(), [](double v) {
            return std::isfinite(v) && std::abs(v) <= kFarWantedCameraLimitMeters;
        })) {
        refusal_ = FarWorldRefusal::InvalidRequests;
        return false;
    }
    // Explicit owner manifests acquire the same immutable water authority as
    // PrepareFrame. A wet bound still has to be contained in their supplied span.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        requests_[i] = requests[i];
        requests_[i].water = fixture_;
        requests_[i].water_bound = fixture_->WaterBound(requests[i].identity.key);
        const auto& bound = requests_[i].water_bound;
        if (!bound) {
            refusal_ = FarWorldRefusal::WaterUnavailable;
            return false;
        }
        if (!ValidFarWorldWaterBound(*bound)) {
            refusal_ = FarWorldRefusal::WaterSpanRefused;
            return false;
        }
        if (!bound->known_dry) {
            const auto& extra_span = requests_[i].intent.extra_span;
            if (!extra_span) {
                refusal_ = FarWorldRefusal::WaterSpanRefused;
                return false;
            }
            const auto& span = *extra_span;
            if (span.min_y > bound->min_y || span.max_y < bound->max_y) {
                refusal_ = FarWorldRefusal::WaterSpanRefused;
                return false;
            }
        }
    }
    requests = std::span(requests_.data(), requests.size());
    const auto outcome = ValidateAndRecordRequests(requests);
    if (outcome != FarWorldRefusal::None) {
        refusal_ = outcome;
        return false;
    }
    diagnostic_old_wanted_.fill(false);
    diagnostic_old_pair_.fill(false);
    for (std::size_t i = 0; i < ledgers_.size(); ++i) {
        const auto& accepted = ledgers_[i].accepted;
        if (!accepted)
            continue;
        const auto old = residency_->Observe(accepted->identity.key);
        diagnostic_old_wanted_[i] = old.has_value();
        diagnostic_old_pair_[i] = old && (old->coverage.state == FarTileState::Uploaded ||
                                          old->coverage.state == FarTileState::Empty);
    }
    if (!residency_->ReplaceWanted(requests)) {
        refusal_ = FarWorldRefusal::InvalidRequests;
        return false;
    }
    for (std::size_t i = 0; i < ledgers_.size(); ++i) {
        const auto& accepted = ledgers_[i].accepted;
        if (!diagnostic_old_wanted_[i] || !accepted)
            continue;
        const auto& old = *accepted;
        const auto next = std::find_if(requests.begin(), requests.end(), [&](const auto& r) {
            return r.identity.key == old.identity.key;
        });
        auto& counters = diagnostic_tiers_[old.identity.key.tier - 1];
        if (next == requests.end())
            ++counters.evicted_range;
        else if (next->identity != old.identity) {
            if (diagnostic_old_pair_[i])
                ++counters.stale_rebuilds;
        }
    }
    ledgers_ = pending_ledgers_;

    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto observed = residency_->Observe(requests[i].identity.key);
        diagnostic_budget_before_[i] =
            observed && observed->eligibility == FarVolumeEligibility::BudgetEvicted;
    }
    last_frame_ = residency_->AdvanceFrame(
        camera[0], camera[2], frame_limits, Producer(), [this](const auto& mesh) {
            return UploadFarVolumeGpu(mesh, *driver_);
        });
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto observed = residency_->Observe(requests[i].identity.key);
        if (!diagnostic_budget_before_[i] && observed &&
            observed->eligibility == FarVolumeEligibility::BudgetEvicted)
            ++diagnostic_tiers_[requests[i].identity.key.tier - 1].evicted_budget;
    }
    return true;
}

bool MakeFarWorldDrawCommand(const FarVolumeDrawRecord& record,
                             const std::array<double, 3>& camera,
                             std::int32_t index_count,
                             FarWorldDrawCommand& command) noexcept {
    if (!record.resource || index_count <= 0 || index_count % 3 != 0 ||
        record.origin_meters.y != record.request.span.min_y)
        return false;
    const std::array<double, 3> origin{static_cast<double>(record.origin_meters.x),
                                       static_cast<double>(record.origin_meters.y),
                                       static_cast<double>(record.origin_meters.z)};
    FarWorldDrawCommand candidate;
    candidate.diagnostic_identity = record.identity;
    candidate.diagnostic_span = {record.request.span.min_y, record.request.span.max_y};
    candidate.diagnostic_water_indices = record.water_indices;
    const auto draw_camera = FarDrawCamera(camera);
    for (std::size_t i = 0; i < origin.size(); ++i) {
        if (!std::isfinite(camera[i]) ||
            std::abs(origin[i]) > kFarVolumeExactCoordinateLimitMeters ||
            std::abs(camera[i]) > kFarWantedCameraLimitMeters)
            return false;
        candidate.relative_origin[i] = static_cast<float>(origin[i] - draw_camera[i]);
        candidate.world_origin[i] = static_cast<float>(origin[i]);
    }
    FarWorldCellOrigin cell_origin;
    if (!MakeFarWorldCellOrigin(origin, cell_origin))
        return false;
    candidate.origin_chunk = {cell_origin.key.x, cell_origin.key.y, cell_origin.key.z};
    candidate.origin_remainder = cell_origin.remainder;
    candidate.tile_edge_meters = static_cast<float>(FarTileEdgeMeters(record.identity.key.tier));
    candidate.arrival_eligible = record.arrival.eligible;
    candidate.finer_outer_radius_meters =
        static_cast<float>(record.arrival.finer_outer_radius_meters);
    for (std::size_t i = 0; i < record.arrival.children.size(); ++i) {
        const auto& child = record.arrival.children[i];
        if (std::abs(static_cast<double>(child.min_y)) > kFarVolumeExactCoordinateLimitMeters ||
            std::abs(static_cast<double>(child.max_y)) > kFarVolumeExactCoordinateLimitMeters)
            return false;
        // Both integer endpoints and the origin lie in +/-2^23 metres, so their
        // differences are integers within +/-2^24 and exactly representable.
        candidate.child_local_y_spans[i] = {
            static_cast<float>(static_cast<double>(child.min_y) - origin[1]),
            static_cast<float>(static_cast<double>(child.max_y) - origin[1])};
    }
    candidate.index_count = index_count;
    candidate.horizontal_outer_clip_meters = record.horizontal_outer_clip_meters;
    candidate.view_ray_bias_meters = record.view_ray_bias_meters;
    command = candidate;
    return true;
}

FarWorldSubmitStats FarWorldRenderer::Submit(const std::array<double, 3>& camera,
                                             const FarWorldPrepareDraw& prepare) {
    CheckOwner();
    terrain_coverage_.Begin(camera);
    FarWorldSubmitStats stats;
    if (session_) {
        if (stopping_ || Selection(FarWorldPurpose::World).effective != FarWorldMode::Ladder) {
            // Empty preparation clears delegated confirmation without drawing.
            (void)session_->Submit(camera, {});
            return stats;
        }
        submitting_ = true;
        try {
            stats = session_->Submit(camera, prepare);
        } catch (...) {
            submitting_ = false;
            throw;
        }
        submitting_ = false;
        return stats;
    }
    for (auto& tier : diagnostic_tiers_) {
        tier.resident.submitted_water_indices = 0;
        tier.draws = 0;
        tier.indices = 0;
        tier.draw_refusals = 0;
    }
    if (!residency_ || stopping_ || !prepare ||
        Selection(FarWorldPurpose::World).effective != FarWorldMode::Ladder)
        return stats;
    submission_refusal_ = FarWorldSubmissionRefusal::None;
    if (!ownership_.complete() || !advanced_frame_ || ownership_.frame() != *advanced_frame_) {
        submission_refusal_ = FarWorldSubmissionRefusal::LiveOwnershipIncomplete;
        ++stats.refused;
        return stats;
    }
    if (!ownership_gpu_charge_) {
        auto charge = memory_->ReserveGpu(kFarTierCount, kFarWorldOwnershipGpuBytes);
        if (!charge) {
            submission_refusal_ = FarWorldSubmissionRefusal::LogicalStoreAdmission;
            ++stats.refused;
            return stats;
        }
        ownership_gpu_charge_.emplace(std::move(*charge));
    }
    const auto finish_submission = [&](bool failed) {
        driver_->UnbindLiveOwnership();
        const auto drained_errors = driver_->TakeDrainedErrorCount();
        if (!failed && drained_errors == 0)
            return;
        // Errors have pass-wide attribution. Invalidate every provisional
        // success, including the fixed five-tier diagnostic counters.
        // Report each provisional draw as refused, or one pass refusal when
        // only binding/restoration failed and no draw was issued.
        stats.refused += std::max(stats.draws, std::size_t{1});
        stats.draws = 0;
        stats.indices = 0;
        stats.water_indices = 0;
        stats.mdi_commands = stats.mdi_indices = 0;
        terrain_coverage_.Clear();
        submission_refusal_ = FarWorldSubmissionRefusal::DrawRejected;
        for (auto& tier : diagnostic_tiers_) {
            tier.draw_refusals += tier.draws;
            tier.draws = 0;
            tier.indices = 0;
            tier.resident.submitted_water_indices = 0;
        }
        if (drained_errors != 0)
            LUMINUMBRA_CORE_WARN("Far-volume pass rejected: {} drained GL errors", drained_errors);
    };
    if (!driver_->BindLiveOwnership(ownership_.cells())) {
        submission_refusal_ = FarWorldSubmissionRefusal::BackendUnavailable;
        driver_->ReleaseLiveOwnership();
        ownership_gpu_charge_.reset();
        ++stats.refused;
        finish_submission(false);
        return stats;
    }
    struct Visit {
        FarWorldRenderer& owner;
        const std::array<double, 3>& camera;
        FarVolumeDrawBatch batch;
        FarWorldSubmitStats& stats;
    } context{*this, camera, {*driver_, prepare}, stats};
    struct ResetSubmission {
        bool& submitting;
        ~ResetSubmission() {
            submitting = false;
        }
    } const reset_submission{submitting_};
    submitting_ = true;
    try {
        residency_->VisitDraws(
            [](void* opaque, const FarVolumeDrawRecord& record) {
                auto& v = *static_cast<Visit*>(opaque);
                const auto* allocation =
                    dynamic_cast<const FarVolumeGlAllocation*>(record.resource);
                auto& tier_stats = v.owner.diagnostic_tiers_[record.identity.key.tier - 1];
                FarWorldDrawCommand command;
                if (!allocation || !MakeFarWorldDrawCommand(
                                       record, v.camera, allocation->index_count(), command)) {
                    ++v.stats.refused;
                    ++tier_stats.draw_refusals;
                    v.owner.submission_refusal_ = FarWorldSubmissionRefusal::DrawRejected;
                    return;
                }
                command.live_cell_count =
                    static_cast<std::int32_t>(v.owner.ownership_.cells().size());
                if (!v.batch.Prepare(*allocation, command) ||
                    (!command.use_draw_record &&
                     !DrawFarVolumeGpu(*allocation, *v.owner.driver_))) {
                    ++v.stats.refused;
                    ++tier_stats.draw_refusals;
                    v.owner.submission_refusal_ = FarWorldSubmissionRefusal::DrawRejected;
                    return;
                }
                tier_stats.resident.submitted_water_indices += record.water_indices;
                v.owner.terrain_coverage_.RecordSubmitted(record);
                if (command.use_draw_record) {
                    ++v.stats.mdi_commands;
                    v.stats.mdi_indices += static_cast<std::size_t>(command.index_count);
                }
                ++v.stats.draws;
                ++tier_stats.draws;
                tier_stats.indices += static_cast<std::size_t>(command.index_count);
                v.stats.indices += static_cast<std::size_t>(command.index_count);
                v.stats.water_indices += record.water_indices;
            },
            &context);
    } catch (...) {
        finish_submission(true);
        throw;
    }
    finish_submission(!context.batch.Finish());
    return stats;
}

void FarWorldRenderer::CaptureDiagnostic(FarWorldSelection selection,
                                         std::uint64_t frame,
                                         const std::array<double, 3>& camera,
                                         float plane,
                                         bool advanced,
                                         std::size_t draws,
                                         std::size_t indices,
                                         std::uint64_t legacy_epoch) {
    CheckOwner();
    diagnostic_.Reset();
    diagnostic_.captured = true;
    diagnostic_.selection = selection;
    const auto cave_policy = CavePolicy(selection);
    diagnostic_.requested_cave_policy = cave_policy.requested;
    diagnostic_.bound_cave_policy = cave_policy.bound;
    diagnostic_.submission_refusal = selection.effective == FarWorldMode::Ladder && selection.submit
                                         ? submission_refusal_
                                         : FarWorldSubmissionRefusal::None;
    diagnostic_.frame = frame;
    diagnostic_.camera = camera;
    diagnostic_.far_plane = plane;
    diagnostic_.world_epoch =
        selection.effective == FarWorldMode::Ladder ? world_epoch_ : legacy_epoch;
    diagnostic_.bake_generation = bake_generation_;
    diagnostic_.advanced = advanced;
    diagnostic_.draws = draws;
    diagnostic_.indices = indices;
    diagnostic_.submission_occurred = draws != 0;
    if (session_) {
        ProjectFarWorldSessionDiagnostic(session_->Diagnostic(), session_numeric_, diagnostic_);
        diagnostic_.source_failure = refresh_work_ && !refresh_failure_.ok()
                                         ? refresh_failure_
                                         : session_->SessionCaptureFailure();
        diagnostic_.refresh_work = refresh_work_;
        return;
    }
    if (advanced && selection.effective == FarWorldMode::Ladder)
        diagnostic_.upload = last_frame_;
    if (fixture_) {
        if (selection.effective == FarWorldMode::Ladder) {
            diagnostic_.water_capability = fixture_->WaterCapability();
            diagnostic_.ladder_water_available =
                diagnostic_.water_capability != FarWorldWaterCapability::Unavailable;
        }
        diagnostic_.content_identity = fixture_->content_identity();
        diagnostic_.numeric = fixture_->numeric();
    }
    if (!residency_)
        return;
    const auto observations = residency_->Snapshot();
    for (std::size_t i = 0; i < observations.size(); ++i) {
        diagnostic_.tiers[i] = diagnostic_tiers_[i];
        diagnostic_.tiers[i].resident = observations[i];
        diagnostic_.tiers[i].resident.submitted_water_indices =
            diagnostic_tiers_[i].resident.submitted_water_indices;
        if (!selection.submit || selection.effective != FarWorldMode::Ladder) {
            diagnostic_.tiers[i].draws = 0;
            diagnostic_.tiers[i].indices = 0;
            diagnostic_.tiers[i].draw_refusals = 0;
            diagnostic_.tiers[i].resident.submitted_water_indices = 0;
        }
    }
    for (const auto& ledger : ledgers_) {
        const auto& accepted = ledger.accepted;
        if (!accepted)
            continue;
        const auto observed = residency_->Observe(accepted->identity.key);
        if (!observed)
            continue; // history also includes keys outside today's wanted set
        if (diagnostic_.tile_count == diagnostic_.tiles.size()) {
            diagnostic_.complete = false;
            break;
        }
        auto& tile = diagnostic_.tiles[diagnostic_.tile_count++];
        tile.desired = observed->desired;
        tile.built = observed->built_identity;
        tile.intent = accepted->intent;
        tile.request = observed->built_request;
        tile.coverage = observed->coverage;
        tile.eligibility = observed->eligibility;
        tile.water_complete = observed->water_complete;
        tile.water_known_dry = observed->water_known_dry;
        tile.terrain_indices = observed->terrain_indices;
        tile.water_indices = observed->water_indices;
        tile.has_pair = tile.coverage.state == FarTileState::Uploaded ||
                        tile.coverage.state == FarTileState::Empty;
    }
}

const FarWorldTerrainCoverage& FarWorldRenderer::TerrainCoverage() const {
    CheckOwner();
    return session_ ? session_->TerrainCoverage() : terrain_coverage_;
}

void FarWorldRenderer::Drain() {
    motion_smoother_.Reset();
    frame_motion_ = {};
    camera_view_x_ = 0.0;
    camera_view_z_ = 0.0;
    pending_seconds_ = 0.0;
    refresh_refusal_ = FarWorldRefusal::None;
    refresh_failure_ = {};
    refresh_work_.reset();
    terrain_coverage_.Clear();
    stopping_ = true;
    // Stop submission and unbind before any queue mutation or GPU retirement.
    // Drawing restores the caller's bindings, but retirement also handles a
    // caller that inspected/bound one of the allocation's native objects.
    if (residency_ && driver_ && driver_->ValidContext()) {
        driver_->UnbindLiveOwnership();
        driver_->BindVertexArray(0);
        driver_->BindBuffer(FarVolumeBufferKind::Vertex, 0);
    }
    // Drain every callback BEFORE releasing immutable authority and charges.
    if (residency_)
        residency_->CancelAndDrain();
    residency_.reset();
    if (driver_)
        driver_->ReleaseLiveOwnership();
    fixture_.reset();
    ownership_gpu_charge_.reset();
    ownership_.Begin(0);
    if (session_) {
        // Keep the memory domain alive through draining and the facade lease.
        const auto pool = session_->MemoryPool(kFarTierCount);
        driver_ = session_->TakeBackend();
        integration_charge_.reset();
        session_.reset();
    }
    session_caves_.reset();
    // Free retained scratch before its charge, including failed bindings.
    std::vector<World::FarTileKey>{}.swap(wanted_);
    integration_charge_.reset();
    memory_.reset();
    ledgers_ = {};
    pending_ledgers_ = {};
    requests_ = {};
    advanced_frame_.reset();
    last_frame_ = {};
    diagnostic_.Reset();
    diagnostic_tiers_ = {};
    submission_refusal_ = FarWorldSubmissionRefusal::None;
    world_epoch_ = 0;
    refusal_ = FarWorldRefusal::ImmutableAuthorityUnavailable;
}
void FarWorldRenderer::WaitForAcceptedCacheWrites() {
    CheckOwner();
    // Immutable volume builds do not enqueue persistent cache writes.
}

void FarWorldRenderer::PrepareWorldSwap() {
    CheckOwner();
    Drain();
}
void FarWorldRenderer::Shutdown() {
    CheckOwner();
    Drain();
    driver_.reset();
}

} // namespace Luminumbra::Rendering
