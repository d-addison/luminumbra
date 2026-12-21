#include "../support/RegionFixtureWorld.h"
#include "luminumbra_common/core/ResidencyContract.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
namespace P = Persistence;
using Mask = P::AuthoritySubHashMask;
constexpr auto kNetworkSlots = Mask::Terrain | Mask::Water | Mask::Entities;

std::shared_ptr<Chunk> PopulatedChunk(const IVec3& coords) {
    auto chunk = std::make_shared<Chunk>(coords);
    chunk->set_state(ChunkState::Idle);
    chunk->sdf_data = {-1.25f, 0.0f, 2.5f};
    chunk->heightmap_data = {1.5f, 3.0f};
    chunk->material_data = {1, 2, 3};
    chunk->water_depth_mm = {0, 100, -10};
    chunk->water_bed_mm = {-20, 30, 80};
    chunk->water_edge_flux = {1, -2, 3, -4};
    chunk->has_water_sim.store(true);
    chunk->current_water_resolution.store(2);
    chunk->water_mesh_generated.store(true);
    chunk->water_mesh_dirty_ticks = 3;
    chunk->max_water_delta_last_tick = 0.125f;
    chunk->ticks_below_threshold = 2;
    chunk->mesh_vertices = {{Vec3(1.0f, 2.0f, 3.0f), Vec3(0.0f, 1.0f, 0.0f), 7u}};
    chunk->mesh_indices = {0, 0, 0};
    chunk->water_mesh_vertices = chunk->mesh_vertices;
    chunk->water_mesh_indices = chunk->mesh_indices;
    chunk->pending_mesh_vertices = chunk->mesh_vertices;
    chunk->pending_mesh_indices = chunk->mesh_indices;
    chunk->pending_water_mesh_vertices = chunk->mesh_vertices;
    chunk->pending_water_mesh_indices = chunk->mesh_indices;
    return chunk;
}

void ExpectSelected(const P::WorldStreamingStateSubHashes& actual,
                    const P::WorldStreamingStateSubHashes& full,
                    Mask requested) {
    using Slot = std::string P::WorldStreamingStateSubHashes::*;
    const std::array<std::pair<Mask, Slot>, 8> slots{{
        {Mask::Terrain, &P::WorldStreamingStateSubHashes::terrain},
        {Mask::Mesh, &P::WorldStreamingStateSubHashes::mesh},
        {Mask::Water, &P::WorldStreamingStateSubHashes::water},
        {Mask::Entities, &P::WorldStreamingStateSubHashes::entities},
        {Mask::Wind, &P::WorldStreamingStateSubHashes::wind},
        {Mask::Weather, &P::WorldStreamingStateSubHashes::weather},
        {Mask::Aether, &P::WorldStreamingStateSubHashes::aether},
        {Mask::AetherState, &P::WorldStreamingStateSubHashes::aether_state},
    }};
    for (const auto& [mask, member] : slots) {
        EXPECT_EQ(actual.*member, P::RequestsSubHash(requested, mask) ? full.*member : "");
    }
}

TEST(RequestedSubHashes, EveryMaskKeepsRequestedBytesAcrossFixturesAndCursors) {
    for (const int fixture : {0, 1, 2}) {
        WorldStreamingState state;
        if (fixture != 0) {
            ASSERT_TRUE(state.insert_chunk(PopulatedChunk(IVec3(-2, 0, 3))));
        }
        if (fixture == 2) {
            auto empty_chunk = std::make_shared<Chunk>(IVec3(4, -1, 0));
            empty_chunk->set_state(ChunkState::Ready);
            ASSERT_TRUE(state.insert_chunk(empty_chunk));
        }
        const auto snapshot = P::SerializeWorldStreamingStateSnapshotJson(state);
        for (const auto cursor :
             {std::uint64_t{0}, std::uint64_t{65}, std::numeric_limits<std::uint64_t>::max()}) {
            SCOPED_TRACE(fixture);
            SCOPED_TRACE(cursor);
            const auto full = P::ComputeWorldStreamingStateSubHashes(state, "entities", cursor);
            // The mask has eight defined bits: exhaust all 256 combinations.
            for (std::uint16_t bits = 0; bits <= 0xffu; ++bits) {
                SCOPED_TRACE(bits);
                const auto requested = static_cast<Mask>(bits);
                const auto sub =
                    P::ComputeWorldStreamingStateSubHashes(state, "entities", cursor, requested);
                ExpectSelected(sub, full, requested);
                const auto chunks_only =
                    P::ComputeWorldStreamingStateSubHashes(state, cursor, requested);
                EXPECT_EQ(chunks_only.terrain, sub.terrain);
                EXPECT_EQ(chunks_only.mesh, sub.mesh);
                EXPECT_EQ(chunks_only.water, sub.water);
                EXPECT_TRUE(chunks_only.entities.empty());
            }
        }
        EXPECT_EQ(P::SerializeWorldStreamingStateSnapshotJson(state), snapshot);
    }
}

TEST(RequestedSubHashes, NetworkCaptureSerializesZeroMeshElementsAndKeepsWorldBytes) {
    WorldStreamingState state;
    ASSERT_TRUE(state.insert_chunk(PopulatedChunk(IVec3(0, 0, 0))));
    const P::AuthorityRuntimeHashes runtime{
        "wind", "weather", "aether", "scent", "ecology", "plant", "aether-state"};
    P::AuthorityRegionalInputs regional;
    regional.require_index = false;
    regional.regions.push_back({{0, 0}, {}, std::uint64_t{42}});
    for (const auto parts : {P::AuthorityCaptureParts::All,
                             P::AuthorityCaptureParts::StreamedAndSubHashes,
                             P::AuthorityCaptureParts::SubHashes,
                             P::AuthorityCaptureParts::Composite,
                             P::AuthorityCaptureParts::Chunk}) {
        for (const bool regions : {false, true}) {
            const auto capture = [&](Mask requested, P::AuthorityHashWork& work) {
                return regions
                           ? P::CaptureAuthorityHashes(
                                 state, 65, regional, "entities", runtime, parts, requested, &work)
                           : P::CaptureAuthorityHashes(state,
                                                       65,
                                                       std::nullopt,
                                                       "entities",
                                                       runtime,
                                                       parts,
                                                       requested,
                                                       &work);
            };
            P::AuthorityHashWork full_work;
            const auto full = capture(Mask::All, full_work);
            ASSERT_TRUE(full.capture.has_value());
            if (!full.capture) {
                return;
            }
            const bool sub = parts == P::AuthorityCaptureParts::All ||
                             parts == P::AuthorityCaptureParts::SubHashes ||
                             parts == P::AuthorityCaptureParts::StreamedAndSubHashes;
            // Four vertex elements and twelve index elements across all eight arrays.
            EXPECT_EQ(full_work.serialized_mesh_elements, sub ? 16u : 0u);
            P::AuthorityHashWork network_work;
            const auto network = capture(kNetworkSlots, network_work);
            ASSERT_TRUE(network.capture.has_value());
            if (!network.capture) {
                return;
            }
            EXPECT_EQ(network_work.serialized_mesh_elements, 0u);
            EXPECT_EQ(network.capture->streamed, full.capture->streamed);
            EXPECT_EQ(network.capture->chunk, full.capture->chunk);
            EXPECT_EQ(network.capture->composite, full.capture->composite);
            ExpectSelected(network.capture->sub, full.capture->sub, kNetworkSlots);
            // Repeated captures accumulate actual work without resetting the diagnostic.
            ASSERT_TRUE(capture(Mask::All, network_work).capture.has_value());
            EXPECT_EQ(network_work.serialized_mesh_elements, full_work.serialized_mesh_elements);
        }
    }
}

TEST(RequestedSubHashes, SessionSkipsUnrequestedRuntimeWorkAndPreservesCompositeDependencies) {
    TestSupport::RegionFixtureWorld fixture;
    world::GameSession session;
    fixture.Configure(session, true);
    EXPECT_TRUE(session.ComputeAetherStateSubHash().empty());
    session.SetAetherStateEnabled(true);
    ASSERT_TRUE(session.CreateTransientWorld("Hash selection", "1337", "default"));
    ASSERT_TRUE(session.LoadWorldStateFrom(fixture.path() / "unmarked-snapshot"));
    auto* energy = session.GetEnergyFieldState();
    ASSERT_NE(energy, nullptr);
    energy->SetAnchorCell(0, 0);
    energy->QueueDeposit(1, 0, 0, 0, 512);
    energy->Tick(1);
    ASSERT_FALSE(session.ComputeAetherStateSubHash().empty());
    ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(PopulatedChunk(IVec3(0, 0, 0))));
    const auto full = session.CaptureAuthorityHashes("entities");
    ASSERT_TRUE(full.capture.has_value());
    if (!full.capture) {
        return;
    }
    for (const auto parts : {P::AuthorityCaptureParts::StreamedAndSubHashes,
                             P::AuthorityCaptureParts::SubHashes,
                             P::AuthorityCaptureParts::All,
                             P::AuthorityCaptureParts::Composite,
                             P::AuthorityCaptureParts::Chunk}) {
        P::AuthorityHashWork work;
        const auto selected =
            session.CaptureAuthorityHashes("entities", parts, kNetworkSlots, &work);
        ASSERT_TRUE(selected.capture.has_value());
        if (!selected.capture) {
            return;
        }
        EXPECT_EQ(work.serialized_mesh_elements, 0u);
        const bool composite =
            parts == P::AuthorityCaptureParts::All || parts == P::AuthorityCaptureParts::Composite;
        if (composite) {
            EXPECT_GT(work.runtime_hashes, 0u);
            EXPECT_EQ(selected.capture->composite, full.capture->composite);
        } else {
            EXPECT_EQ(work.runtime_hashes, 0u);
        }
        const bool sub = parts != P::AuthorityCaptureParts::Composite &&
                         parts != P::AuthorityCaptureParts::Chunk;
        ExpectSelected(selected.capture->sub, full.capture->sub, sub ? kNetworkSlots : Mask::None);
    }
    P::AuthorityHashWork refused_work;
    const auto refused = session.CaptureAuthorityHashes(
        "entities", P::AuthorityCaptureParts::All, static_cast<Mask>(0x100u), &refused_work);
    EXPECT_EQ(refused.status, P::AuthorityCaptureStatus::PreparationRefused);
    EXPECT_FALSE(refused.capture.has_value());
    EXPECT_EQ(refused_work.runtime_hashes, 0u);
    EXPECT_EQ(refused_work.serialized_mesh_elements, 0u);
    const auto repeated = session.CaptureAuthorityHashes("entities");
    ASSERT_TRUE(repeated.capture.has_value());
    if (!repeated.capture) {
        return;
    }
    EXPECT_EQ(repeated.capture->composite, full.capture->composite);
    ExpectSelected(repeated.capture->sub, full.capture->sub, Mask::All);
    // Runtime singleton masks exercise the state-only aether dependency separately.
    for (const auto mask :
         {Mask::Wind, Mask::Weather, Mask::Aether, Mask::AetherState, Mask::None, Mask::All}) {
        const auto selected =
            session.CaptureAuthorityHashes("entities", P::AuthorityCaptureParts::SubHashes, mask);
        ASSERT_TRUE(selected.capture.has_value());
        if (!selected.capture) {
            return;
        }
        ExpectSelected(selected.capture->sub, full.capture->sub, mask);
    }
}

TEST(RequestedSubHashes, InvalidMasksAndUnavailableInputsPublishNoCapture) {
    WorldStreamingState state;
    auto chunk = PopulatedChunk(IVec3(0, 0, 0));
    ASSERT_TRUE(state.insert_chunk(chunk));
    P::AuthorityRegionalInputs regional;
    const auto invalid = static_cast<Mask>(0x100u);
    EXPECT_THROW(P::ComputeWorldStreamingStateSubHashes(state, 0, invalid), std::invalid_argument);
    EXPECT_THROW(P::CanonicalAuthorityBytes_for_testing(state, invalid), std::invalid_argument);
    EXPECT_THROW(P::ComputeWorldStreamingStateSubHashes(state, "", 0, invalid),
                 std::invalid_argument);
    world::GameSession absent;
    for (const auto mask : {Mask::None, kNetworkSlots, invalid}) {
        P::AuthorityHashWork work;
        const auto no_session = absent.CaptureAuthorityHashes(
            {}, P::AuthorityCaptureParts::StreamedAndSubHashes, mask, &work);
        EXPECT_FALSE(no_session.capture.has_value());
        EXPECT_EQ(no_session.status,
                  mask == invalid ? P::AuthorityCaptureStatus::PreparationRefused
                                  : P::AuthorityCaptureStatus::MissingCursor);
        for (const bool regions : {false, true}) {
            const auto capture = [&](std::optional<std::uint64_t> cursor) {
                return regions ? P::CaptureAuthorityHashes(state,
                                                           cursor,
                                                           regional,
                                                           {},
                                                           {},
                                                           P::AuthorityCaptureParts::All,
                                                           mask,
                                                           &work)
                               : P::CaptureAuthorityHashes(state,
                                                           cursor,
                                                           std::nullopt,
                                                           {},
                                                           {},
                                                           P::AuthorityCaptureParts::All,
                                                           mask,
                                                           &work);
            };
            EXPECT_FALSE(capture(std::nullopt).capture.has_value());
            if (mask == invalid) {
                EXPECT_FALSE(capture(0).capture.has_value());
            } else {
                chunk->mark_voxel_data_dirty();
                chunk->set_state(ChunkState::Loading);
                EXPECT_EQ(capture(0).status, P::AuthorityCaptureStatus::IncompleteOwner);
                chunk->set_state(ChunkState::Idle);
            }
        }
        EXPECT_EQ(work.serialized_mesh_elements, 0u);
        EXPECT_EQ(work.runtime_hashes, 0u);
    }
}

// Fractional, negative and sub-normal-scale floats exercise the shortest round-trip number
// formatting that every chunk group feeds to the checksum.
std::shared_ptr<Chunk> DenseChunk(const IVec3& coords) {
    auto chunk = PopulatedChunk(coords);
    chunk->sdf_data.clear();
    chunk->heightmap_data.clear();
    chunk->mesh_vertices.clear();
    chunk->mesh_indices.clear();
    for (int i = 0; i < 97; ++i) {
        const float value = static_cast<float>(i - 48) * 0.1f + 1.0e-7f * static_cast<float>(i);
        chunk->sdf_data.push_back(value);
        chunk->heightmap_data.push_back(value * -3.0f);
        chunk->mesh_vertices.push_back({Vec3(value, 1.0f / static_cast<float>(i + 1), -value),
                                        Vec3(0.0f, 0.6f, 0.8f),
                                        static_cast<std::uint32_t>(i)});
        chunk->mesh_indices.push_back(static_cast<std::uint32_t>(i));
    }
    chunk->max_water_delta_last_tick = 0.3f;
    return chunk;
}

// Pinned before the hash path stopped materializing canonical text: the streamed checksum
// must keep every world hash and sub-hash byte-identical, and the mesh work counter unchanged.
TEST(RequestedSubHashes, StreamedChecksumsKeepPinnedWorldAndSubHashes) {
    WorldStreamingState state;
    ASSERT_TRUE(state.insert_chunk(DenseChunk(IVec3(1, 0, -2))));
    ASSERT_TRUE(state.insert_chunk(PopulatedChunk(IVec3(-2, 0, 3))));
    auto empty_chunk = std::make_shared<Chunk>(IVec3(4, -1, 0));
    empty_chunk->set_state(ChunkState::Ready);
    ASSERT_TRUE(state.insert_chunk(empty_chunk));
    for (const auto cursor : {std::uint64_t{0}, std::uint64_t{65}}) {
        SCOPED_TRACE(cursor);
        P::AuthorityHashWork work;
        const auto world = P::ComputeWorldStreamingStateHash(state, cursor, &work);
        const auto sub =
            P::ComputeWorldStreamingStateSubHashes(state, "entities", cursor, Mask::All, &work);
        const bool legacy = cursor == 0;
        EXPECT_EQ(world, legacy ? "025549028ed40b1d" : "dea957f0e336f549");
        EXPECT_EQ(sub.terrain, "9727a2693b66f6ea");
        EXPECT_EQ(sub.mesh, "e39dba7a5c46b71c");
        EXPECT_EQ(sub.water,
                  legacy ? "cc82d12d090176e1"
                         : "cc82d12d090176e1|waterSimCursor:v1:c26f1a5c7518d981");
        EXPECT_EQ(sub.entities, P::StableChecksum("entities"));
        EXPECT_EQ(work.serialized_mesh_elements, 222u);

        P::AuthorityHashWork combined_work;
        const auto result = P::CaptureAuthorityHashes(state,
                                                      cursor,
                                                      std::nullopt,
                                                      "entities",
                                                      {},
                                                      P::AuthorityCaptureParts::All,
                                                      Mask::All,
                                                      &combined_work);
        ASSERT_TRUE(result.capture.has_value());
        if (!result.capture)
            return;
        const auto& capture = *result.capture;
        EXPECT_EQ(capture.streamed, world);
        EXPECT_EQ(capture.chunk, world);
        ExpectSelected(capture.sub, sub, Mask::All);
        EXPECT_EQ(combined_work.serialized_mesh_elements, work.serialized_mesh_elements);
        EXPECT_GT(combined_work.serialized_terrain_elements, 0u);
        EXPECT_EQ(combined_work.serialized_terrain_elements * 2, work.serialized_terrain_elements);
    }
}
// All source scalar widths and nested layouts go through the same writer as production.
// Nonfinite floats are admitted here directly, without going through save/load validation.
TEST(RequestedSubHashes, DirectBytesMatchReferenceTreesForEveryMask) {
    for (const int fixture : {0, 1, 2}) {
        WorldStreamingState state;
        if (fixture != 0) {
            auto chunk = PopulatedChunk(IVec3(-2, 0, 3));
            chunk->sdf_data = {-0.0f,
                               1.0f,
                               -1.25f,
                               0.1f,
                               std::numeric_limits<float>::denorm_min(),
                               std::numeric_limits<float>::min(),
                               std::numeric_limits<float>::max(),
                               std::numeric_limits<float>::lowest(),
                               std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity(),
                               -std::numeric_limits<float>::infinity()};
            chunk->heightmap_data = chunk->sdf_data;
            chunk->material_data = {0, 127, 128, 255};
            chunk->water_bed_mm = {std::numeric_limits<std::int32_t>::min(),
                                   -1,
                                   std::numeric_limits<std::int32_t>::max()};
            chunk->water_depth_mm = chunk->water_bed_mm;
            chunk->water_edge_flux = chunk->water_bed_mm;
            chunk->ticks_below_threshold = std::numeric_limits<int>::min();
            chunk->mesh_version.store(std::numeric_limits<std::uint32_t>::max());
            chunk->mesh_vertices.clear();
            for (const auto sample : chunk->sdf_data) {
                chunk->mesh_vertices.push_back({Vec3(sample, -sample, 1.0f),
                                                Vec3(-0.0f, 0.1f, sample),
                                                std::numeric_limits<std::uint32_t>::max()});
            }
            chunk->mesh_indices = {0, std::numeric_limits<std::uint32_t>::max()};
            chunk->water_mesh_vertices = chunk->mesh_vertices;
            chunk->pending_mesh_vertices = chunk->mesh_vertices;
            chunk->pending_water_mesh_vertices = chunk->mesh_vertices;
            if (fixture == 1) {
                chunk->mark_sdf_loaded_or_edited();
                chunk->mark_water_data_dirty();
                chunk->max_water_delta_last_tick = -0.0f;
            } else {
                // Generated terrain with indexed water exercises the optional nested flag.
                chunk->mark_sdf_generated_current_params();
                chunk->mark_water_data_dirty();
                chunk->max_water_delta_last_tick = std::numeric_limits<float>::infinity();
            }
            ASSERT_TRUE(state.insert_chunk(chunk));
            auto empty_chunk = std::make_shared<Chunk>(IVec3(4, -1, 0));
            empty_chunk->set_state(ChunkState::Ready);
            ASSERT_TRUE(state.insert_chunk(empty_chunk));
            ASSERT_TRUE(state.insert_chunk(DenseChunk(IVec3(1, 0, -2))));
        }
        const auto reference_region = P::RegionContentValues_for_testing(state);
        P::RegionContentHasher region(true);
        auto chunks = state.snapshot_chunks();
        std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
            return lhs->get_id() < rhs->get_id();
        });
        for (const auto& chunk : chunks) {
            region.append(*chunk);
        }
        EXPECT_EQ(region.value(), reference_region[0]);
        EXPECT_EQ(region.terrain_value(), std::optional{reference_region[1]});
        EXPECT_EQ(region.water_value(), std::optional{reference_region[2]});
        for (const auto cursor : {std::uint64_t{0}, std::uint64_t{65}}) {
            SCOPED_TRACE(fixture);
            SCOPED_TRACE(cursor);
            std::string reference_world_bytes;
            P::AuthorityHashWork reference_world_work;
            const auto reference_world = P::ComputeWorldStreamingStateHash_for_testing(
                state, cursor, &reference_world_work, &reference_world_bytes);
            P::AuthorityHashWork world_work;
            EXPECT_EQ(P::ComputeWorldStreamingStateHash(state, cursor, &world_work),
                      reference_world);
            EXPECT_EQ(world_work.serialized_mesh_elements,
                      reference_world_work.serialized_mesh_elements);
            // Exhaust all eight selection bits, including each caller's combined mask.
            for (std::uint16_t bits = 0; bits <= 0xffu; ++bits) {
                SCOPED_TRACE(bits);
                const auto mask = static_cast<Mask>(bits);
                std::array<std::string, 4> reference_bytes;
                reference_bytes[0] = reference_world_bytes;
                P::AuthorityHashWork reference_work;
                const auto reference_sub = P::ComputeWorldStreamingStateSubHashes_for_testing(
                    state, cursor, mask, &reference_work, &reference_bytes);
                EXPECT_EQ(P::CanonicalAuthorityBytes_for_testing(state, mask), reference_bytes);
                P::AuthorityHashWork work;
                const auto sub = P::ComputeWorldStreamingStateSubHashes(state, cursor, mask, &work);
                ExpectSelected(sub, reference_sub, mask);
                EXPECT_EQ(work.serialized_mesh_elements, reference_work.serialized_mesh_elements);
                std::string streamed;
                const auto combined =
                    P::ComputeWorldStreamingStateSubHashes(state, cursor, mask, nullptr, &streamed);
                EXPECT_EQ(streamed, reference_world);
                ExpectSelected(combined, reference_sub, mask);
                for (const std::string& entities :
                     {std::string(), std::string("entities\n\"\\\xc3\xa9")}) {
                    const auto with_entities =
                        P::ComputeWorldStreamingStateSubHashes(state, entities, cursor, mask);
                    EXPECT_EQ(with_entities.entities,
                              P::RequestsSubHash(mask, Mask::Entities) ? P::StableChecksum(entities)
                                                                       : "");
                    EXPECT_EQ(with_entities.terrain, sub.terrain);
                    EXPECT_EQ(with_entities.mesh, sub.mesh);
                    EXPECT_EQ(with_entities.water, sub.water);
                }
            }
        }
    }
}

TEST(RequestedSubHashes, DirectStringEncodingAndResidencyCoverageRetainContract) {
    for (const std::string& text : {std::string(),
                                    std::string("quote\" slash/ backslash\\"),
                                    std::string("\b\f\n\r\t"),
                                    std::string("\xc3\xa9\xe6\xb0\xb4\xf0\x9f\x98\x80"),
                                    std::string("\0\x01\x1f", 3)}) {
        EXPECT_EQ(P::CanonicalAuthorityString_for_testing(text), nlohmann::json(text).dump());
    }
    EXPECT_THROW(P::CanonicalAuthorityString_for_testing(std::string("\xff", 1)),
                 nlohmann::json::type_error);
    EXPECT_TRUE(P::UnclassifiedChunkFields_for_testing("").empty());
    EXPECT_TRUE(P::UnclassifiedChunkFields_for_testing("water_state").empty());
    EXPECT_EQ(P::UnclassifiedChunkFields_for_testing("unclassified_authority_probe"),
              std::vector<std::string>{"unclassified_authority_probe"});
}

// Chunks that together make every optional ChunkToJson section appear: populated and empty
// arrays, legacy chunks without water authority, generated and edited indexed water.
std::vector<std::shared_ptr<Chunk>> KeyCoverageChunks() {
    std::vector<std::shared_ptr<Chunk>> chunks;
    chunks.push_back(PopulatedChunk(IVec3(0, 0, 0)));
    auto generated = PopulatedChunk(IVec3(1, 0, 0));
    generated->mark_sdf_generated_current_params();
    generated->mark_water_data_dirty();
    chunks.push_back(generated);
    auto edited = PopulatedChunk(IVec3(2, 0, 0));
    edited->mark_sdf_loaded_or_edited();
    edited->mark_water_data_dirty();
    chunks.push_back(edited);
    auto empty = std::make_shared<Chunk>(IVec3(3, 0, 0));
    empty->set_state(ChunkState::Ready);
    chunks.push_back(empty);
    return chunks;
}

std::set<std::string> KeySet(const std::vector<std::string>& keys) {
    return {keys.begin(), keys.end()};
}

void FlattenKeys(const nlohmann::json& object,
                 const std::string& prefix,
                 std::set<std::string>& out) {
    for (const auto& [name, value] : object.items()) {
        out.insert(prefix + name);
        if (value.is_object()) {
            FlattenKeys(value, prefix + name + ".", out);
        }
    }
}

// The canonical writer iterates the sorted field inventory instead of the serialized object, so
// a key added to ChunkToJson but not to the inventory would silently leave the authority hash.
// Fail closed: the keys ChunkToJson really emits must equal the inventory-derived set exactly.
TEST(RequestedSubHashes, EmittedChunkKeysEqualSerializedFieldInventory) {
    // Members of the nested water_state object. All but terrain_authoritative are also
    // top-level inventory names. terrain_authoritative only exists inside water_state.
    const std::array<std::string, 8> water_state_members{"current_water_resolution",
                                                         "has_water_sim",
                                                         "is_water_sleeping",
                                                         "max_water_delta_last_tick",
                                                         "terrain_authoritative",
                                                         "ticks_below_threshold",
                                                         "water_mesh_dirty_ticks",
                                                         "water_mesh_generated"};
    // Snapshot-only ownership metadata, emitted only when authority is preserved. It is never
    // part of the authority hash projection.
    const std::set<std::string> snapshot_only{
        "authority", "authority.terrain_edited", "authority.water_owned", "water_authority"};

    const auto inventory_vector = P::ChunkSerializedFieldInventory_for_testing();
    const auto inventory = KeySet(inventory_vector);
    ASSERT_EQ(inventory.size(), inventory_vector.size());
    ASSERT_TRUE(std::is_sorted(inventory_vector.begin(), inventory_vector.end()));
    std::set<std::string> expected = inventory;
    for (const auto& member : water_state_members) {
        expected.insert("water_state." + member);
    }
    for (const char* axis : {"coords.x", "coords.y", "coords.z"}) {
        expected.insert(axis);
    }

    std::set<std::string> emitted_union;
    std::set<std::string> snapshot_union;
    for (const auto& chunk : KeyCoverageChunks()) {
        SCOPED_TRACE(chunk->get_id());
        const auto emitted = KeySet(P::ChunkEmittedKeys_for_testing(*chunk, false));
        const auto preserved = KeySet(P::ChunkEmittedKeys_for_testing(*chunk, true));
        for (const auto& key : emitted) {
            EXPECT_TRUE(expected.contains(key)) << "emitted but not inventoried: " << key;
        }
        for (const auto& key : preserved) {
            if (!emitted.contains(key)) {
                EXPECT_TRUE(snapshot_only.contains(key)) << "unexpected snapshot-only key: " << key;
                snapshot_union.insert(key);
            }
        }
        emitted_union.insert(emitted.begin(), emitted.end());
    }
    // Every inventoried and nested key must actually be exercised, so a stale inventory entry
    // (listed but never emitted) fails as well.
    EXPECT_EQ(emitted_union, expected);
    EXPECT_EQ(snapshot_union, snapshot_only);

    // Every residency class is represented, and every classified field is serialized, either
    // as an inventoried hash field or as snapshot-only ownership metadata.
    std::set<luminumbra::core::ResidencyClass> classes;
    for (const auto& entry : luminumbra::core::kChunkFieldResidency) {
        classes.insert(entry.residency);
        const std::string field(entry.field);
        if (snapshot_only.contains(field)) {
            EXPECT_TRUE(snapshot_union.contains(field)) << field;
        } else {
            EXPECT_TRUE(inventory.contains(field)) << "classified but not inventoried: " << field;
            EXPECT_TRUE(emitted_union.contains(field)) << field;
        }
    }
    EXPECT_TRUE(classes.contains(luminumbra::core::ResidencyClass::Sim));
    EXPECT_TRUE(classes.contains(luminumbra::core::ResidencyClass::Render));
    EXPECT_TRUE(P::UnclassifiedChunkFields_for_testing("").empty());
}

// The bytes the production writer emits must carry exactly the keys the reference serializer
// emits for every hash-feeding field, nested water_state members included.
TEST(RequestedSubHashes, WriterBytesCarryEveryHashFeedingEmittedKey) {
    for (const auto& chunk : KeyCoverageChunks()) {
        SCOPED_TRACE(chunk->get_id());
        std::set<std::string> expected;
        for (const auto& key : P::ChunkEmittedKeys_for_testing(*chunk, false)) {
            bool hashed = true;
            for (const auto& entry : luminumbra::core::kChunkFieldResidency) {
                const std::string_view name(entry.field);
                const bool match = key == name || key == "water_state." + std::string(name);
                if (match && !luminumbra::core::MayFeedWorldHash(entry.residency)) {
                    hashed = false;
                }
            }
            if (hashed) {
                expected.insert(key);
            }
        }
        WorldStreamingState state;
        ASSERT_TRUE(state.insert_chunk(chunk));
        const auto bytes = P::CanonicalAuthorityBytes_for_testing(state, Mask::None)[0];
        const auto document = nlohmann::json::parse(bytes);
        ASSERT_EQ(document.at("chunks").size(), 1u);
        std::set<std::string> written;
        FlattenKeys(document.at("chunks").at(0), std::string(), written);
        EXPECT_EQ(written, expected);
    }
}

TEST(RequestedSubHashes, CombinedCaptureKeepsCompositeIndependentOfEntitySnapshot) {
    WorldStreamingState state;
    ASSERT_TRUE(state.insert_chunk(PopulatedChunk(IVec3(0, 0, 0))));
    const P::AuthorityRuntimeHashes runtime{
        "wind", "weather", "aether", "scent", "ecology", "plant", "aether-state"};
    P::AuthorityRegionalInputs regional;
    regional.require_index = false;
    regional.regions.push_back({{0, 0}, {}, std::uint64_t{42}});
    for (const bool regions : {false, true}) {
        const auto capture = [&](const std::string& entities, P::AuthorityCaptureParts parts) {
            return regions
                       ? P::CaptureAuthorityHashes(state, 65, regional, entities, runtime, parts)
                       : P::CaptureAuthorityHashes(
                             state, 65, std::nullopt, entities, runtime, parts);
        };
        const auto separate_world = capture({}, P::AuthorityCaptureParts::Composite);
        const auto separate_sub = capture("avatar entities", P::AuthorityCaptureParts::SubHashes);
        const auto combined = capture("avatar entities", P::AuthorityCaptureParts::All);
        ASSERT_TRUE(separate_world.capture.has_value());
        ASSERT_TRUE(separate_sub.capture.has_value());
        ASSERT_TRUE(combined.capture.has_value());
        if (!separate_world.capture || !separate_sub.capture || !combined.capture) {
            return;
        }
        EXPECT_EQ(combined.capture->composite, separate_world.capture->composite);
        ExpectSelected(combined.capture->sub, separate_sub.capture->sub, Mask::All);
    }
}

TEST(RequestedSubHashes, ReusingRegionalDigestsCannotReuseTheWaterCursor) {
    WorldStreamingState state;
    ASSERT_TRUE(state.insert_chunk(PopulatedChunk(IVec3(0, 0, 0))));
    const auto arrays = P::SerializeWorldStreamingStateSnapshotJson(state);
    // The participating owners and their digests stay fixed while the global window rotates.
    const std::optional<P::AuthorityRegionDigests> projection{
        P::AuthorityRegionDigests{{{0, 0}, 42}}};
    const auto first = P::CaptureAuthorityHashes(state, 65, projection);
    const auto next = P::CaptureAuthorityHashes(state, 66, projection);
    const auto first_capture = first.capture;
    const auto next_capture = next.capture;
    if (!first_capture.has_value()) {
        FAIL() << "first capture was refused";
    }
    if (!next_capture.has_value()) {
        FAIL() << "next capture was refused";
    }
    const auto& before = first_capture.value();
    const auto& after = next_capture.value();
    EXPECT_EQ(P::SerializeWorldStreamingStateSnapshotJson(state), arrays);
    EXPECT_EQ(before.sub.terrain, after.sub.terrain);
    EXPECT_EQ(before.sub.water.substr(0, 16), after.sub.water.substr(0, 16));
    EXPECT_NE(before.sub.water, after.sub.water);
    EXPECT_NE(before.streamed, after.streamed);
    EXPECT_NE(before.chunk, after.chunk);
    EXPECT_NE(before.composite, after.composite);
    EXPECT_EQ(before.chunk, P::StableChecksum("authoritative_chunks:v2:65:0,0:42;"));
    EXPECT_EQ(after.chunk, P::StableChecksum("authoritative_chunks:v2:66:0,0:42;"));
    const auto separate = P::CaptureAuthorityHashes(
        state, 66, projection, {}, {}, P::AuthorityCaptureParts::Composite, Mask::None);
    const auto separate_capture = separate.capture;
    if (!separate_capture.has_value()) {
        FAIL() << "separate composite capture was refused";
    }
    EXPECT_EQ(separate_capture.value().composite, after.composite);
    EXPECT_TRUE(separate_capture.value().sub.water.empty());
}

TEST(RequestedSubHashes, MissingWaterOwnerCannotMasqueradeAsCursorZero) {
    TestSupport::RegionFixtureWorld fixture;
    world::GameSession session;
    fixture.Configure(session, false);
    auto* world = session.GetWorldSystem();
    world->SetWaterSimWindowCursor(65);
    const auto before = session.CaptureAuthorityHashes();
    const auto before_capture = before.capture;
    if (!before_capture.has_value()) {
        FAIL() << "baseline capture was refused";
    }
    const auto save = session.GetWorldSaveDir();
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    world->SetWaterSystem(nullptr);
    for (const auto parts : {P::AuthorityCaptureParts::All,
                             P::AuthorityCaptureParts::Composite,
                             P::AuthorityCaptureParts::Chunk,
                             P::AuthorityCaptureParts::SubHashes,
                             P::AuthorityCaptureParts::StreamedAndSubHashes}) {
        const auto refused = session.CaptureAuthorityHashes({}, parts);
        EXPECT_EQ(refused.status, P::AuthorityCaptureStatus::MissingCursor);
        EXPECT_FALSE(refused.capture.has_value());
    }
    EXPECT_FALSE(session.SaveWorldStateTo(save));
    EXPECT_FALSE(session.LoadWorldStateFrom(save));
    world->SetWaterSystem(session.GetWaterSystem());
    world->SetWaterSimWindowCursor(0);
    ASSERT_TRUE(session.LoadWorldStateFrom(save));
    EXPECT_EQ(world->GetWaterSimWindowCursor(), 65u);
    const auto restored = session.CaptureAuthorityHashes();
    const auto restored_capture = restored.capture;
    if (!restored_capture.has_value()) {
        FAIL() << "restored capture was refused";
    }
    EXPECT_EQ(restored_capture.value().composite, before_capture.value().composite);
    EXPECT_EQ(restored_capture.value().sub.water, before_capture.value().sub.water);
}
} // namespace
