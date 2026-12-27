#include "FarLodStore.h"

#include "HydraulicErosion.h"
#include "LakeField.h"
#include "MarchingCubes.h"
#include "core/Crc32.h"
#include "persistence/SaveFormatRegistry.h"
#include "persistence/SavedInputLimits.h"
#include "persistence/WorldSaveService.h"
#include "systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Luminumbra::World {
namespace {

constexpr u64 kFnvOffsetBasis = 14695981039346656037ull;
constexpr u64 kFnvPrime = 1099511628211ull;

void FnvMix(u64& hash, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<u64>(bytes[i]);
        hash *= kFnvPrime;
    }
}

// Mixes the value's object representation in canonical little-endian byte order so the hash does
// not depend on the host byte order (identical to the previous native-order mixing on little-endian
// hosts).
template<typename T>
void FnvMixValue(u64& hash, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>, "FnvMixValue hashes the object representation");
    std::array<unsigned char, sizeof(T)> bytes{};
    std::memcpy(bytes.data(), &value, sizeof(T));
    if constexpr (std::endian::native == std::endian::big) {
        std::reverse(bytes.begin(), bytes.end());
    }
    FnvMix(hash, bytes.data(), bytes.size());
}

void AppendBytes(std::string& buffer, const void* data, std::size_t size) {
    if (size != 0)
        buffer.append(static_cast<const char*>(data), size);
}

template<typename T>
void AppendValue(std::string& buffer, const T& value) {
    AppendBytes(buffer, &value, sizeof(T));
}

template<typename T>
bool ReadValue(std::string_view buffer, std::size_t& offset, T& out) {
    if (offset > buffer.size() || sizeof(T) > buffer.size() - offset) {
        return false;
    }
    std::memcpy(&out, buffer.data() + offset, sizeof(T));
    offset += sizeof(T);
    return true;
}

constexpr u8 kTileRecordFlagEdited = 0x01;
constexpr auto kFarLodPayloadMagic = Persistence::FormatGate::kFarMagic;
constexpr u16 kFarLodPayloadVersion = Persistence::FormatGate::kFarRevision;
constexpr u8 kFarLodMaterialAnalytic = 0xff;

int FloorDiv(int value, int divisor) {
    const int quotient = value / divisor;
    const int remainder = value % divisor;
    return (remainder != 0 && ((remainder < 0) != (divisor < 0))) ? quotient - 1 : quotient;
}

bool ReadBytes(std::string_view buffer, std::size_t& offset, void* out, std::size_t size) {
    if (offset > buffer.size() || size > buffer.size() - offset) {
        return false;
    }
    if (size != 0) {
        std::memcpy(out, buffer.data() + offset, size);
    }
    offset += size;
    return true;
}

bool IsValidSourceKind(FarLodBrickSourceKind source_kind) {
    return source_kind == FarLodBrickSourceKind::RegenerableCache ||
           source_kind == FarLodBrickSourceKind::Authoritative;
}

bool IsValidFarLodTier(FarLodTier tier) {
    return tier == FarLodTier::F1 || tier == FarLodTier::F2;
}

bool BrickLess(const FarLodSdfBrickDescriptor& left, const FarLodSdfBrickDescriptor& right) {
    if (left.local_chunk_z != right.local_chunk_z) {
        return left.local_chunk_z < right.local_chunk_z;
    }
    if (left.local_chunk_x != right.local_chunk_x) {
        return left.local_chunk_x < right.local_chunk_x;
    }
    return left.chunk_y < right.chunk_y;
}

bool SameBrickKey(const FarLodSdfBrickDescriptor& left, const FarLodSdfBrickDescriptor& right) {
    return left.local_chunk_x == right.local_chunk_x && left.local_chunk_z == right.local_chunk_z &&
           left.chunk_y == right.chunk_y;
}

u32 Crc32(const i16* density_q, const u8* material, std::size_t count) {
    Core::Crc32Accumulator crc;
    crc.Update(density_q, count * sizeof(i16));
    crc.Update(material, count);
    return crc.Value();
}

std::atomic<u64>& BrickValidationCounter() {
    static std::atomic<u64> counter{0};
    return counter;
}

bool ValidateTileStreams(const FarLodTile& tile, std::string* error) {
    if (!tile.sdf_bricks.empty())
        BrickValidationCounter().fetch_add(1, std::memory_order_relaxed);
    if (!IsValidFarLodTier(tile.tier)) {
        if (error)
            *error = "far-LOD tile has an invalid tier";
        return false;
    }
    const std::size_t background_count = tile.sample_count();
    if (tile.samples_per_side != FarLodSamplesPerSide(tile.tier) ||
        tile.height_q.size() != background_count || tile.material.size() != background_count ||
        tile.flags.size() != background_count) {
        if (error)
            *error = "far-LOD tile has inconsistent background arrays";
        return false;
    }

    const std::size_t samples_per_brick = FarLodSdfBrickSampleCount(tile.tier);
    if (tile.sdf_bricks.size() > std::numeric_limits<std::size_t>::max() / samples_per_brick ||
        tile.sdf_density_q.size() != tile.sdf_bricks.size() * samples_per_brick ||
        tile.sdf_material.size() != tile.sdf_bricks.size() * samples_per_brick) {
        if (error)
            *error = "far-LOD tile has inconsistent SDF brick streams";
        return false;
    }
    for (std::size_t index = 0; index < tile.sdf_bricks.size(); ++index) {
        const FarLodSdfBrickDescriptor& descriptor = tile.sdf_bricks[index];
        if (descriptor.local_chunk_x >= 32u || descriptor.local_chunk_z >= 32u ||
            descriptor.reserved != 0 || !IsValidSourceKind(descriptor.source_kind) ||
            (index != 0 && !BrickLess(tile.sdf_bricks[index - 1], descriptor))) {
            if (error)
                *error = "far-LOD tile has invalid or unsorted SDF brick descriptors";
            return false;
        }
        const std::size_t payload_offset = index * samples_per_brick;
        for (std::size_t sample = 0; sample < samples_per_brick; ++sample) {
            if (tile.sdf_density_q[payload_offset + sample] == kFarLodSdfInvalid) {
                if (error)
                    *error = "far-LOD tile contains an invalid SDF density sentinel";
                return false;
            }
        }
        if (descriptor.payload_crc32 != Crc32(tile.sdf_density_q.data() + payload_offset,
                                              tile.sdf_material.data() + payload_offset,
                                              samples_per_brick)) {
            if (error)
                *error = "far-LOD tile SDF brick CRC mismatch";
            return false;
        }
    }
    return true;
}

void PushError(std::vector<std::string>* errors, const std::string& message) {
    if (errors) {
        errors->push_back(message);
    }
}

} // namespace

u16 QuantizeFarLodHeight(float world_height) {
    const float scaled = (world_height - kFarLodHeightQuantMin) * kFarLodHeightQuantScale;
    const float clamped = std::clamp(scaled, 0.0f, 65535.0f);
    return static_cast<u16>(std::lround(clamped));
}

float DequantizeFarLodHeight(u16 height_q) {
    return kFarLodHeightQuantMin + static_cast<float>(height_q) / kFarLodHeightQuantScale;
}

u64 ComputeTerrainParamsHash(const Systems::TerrainGenParams& params, int seed) {
    u64 hash = kFnvOffsetBasis;
    FnvMixValue(hash, seed);
    if (params.surface_sampling_revision >= Systems::kClimateTerrainRevision) {
        FnvMixValue(hash, params.surface_sampling_revision);
        if (params.biomes_enabled) {
            FnvMixValue(hash, params.temperature_frequency);
            FnvMixValue(hash, params.humidity_frequency);
        }
    }
    FnvMixValue(hash, params.base_frequency);
    FnvMixValue(hash, params.base_amplitude);
    FnvMixValue(hash, params.octaves);
    FnvMixValue(hash, params.persistence);
    FnvMixValue(hash, params.lacunarity);
    FnvMixValue(hash, params.height_offset);
    FnvMixValue(hash, static_cast<u8>(params.caves_enabled ? 1 : 0));
    FnvMixValue(hash, params.cave_frequency);
    FnvMixValue(hash, params.cave_threshold);
    FnvMixValue(hash, params.cave_carve_value);
    if (params.caves_enabled) {
        // The sole cave implementation now includes the complete noise router.
        FnvMixValue(hash, params.spaghetti_frequency);
        FnvMixValue(hash, params.spaghetti_thickness);
        FnvMixValue(hash, params.worley_frequency);
        FnvMixValue(hash, params.worley_threshold);
    }
    FnvMixValue(hash, static_cast<u8>(params.island_mask_enabled ? 1 : 0));
    FnvMixValue(hash, params.island_mask_frequency);
    // mix the biome-table content hash ONLY when biomes are enabled, so
    // pristine far-LOD tiles self-invalidate on a table content change
    // in the stable terrain identity. Worlds without biomes contribute nothing
    // here, keeping every pre-biome far-tile cache key byte-identical (the
    // disabled path stays byte-zero; FarLodStore fixtures pass unchanged).
    if (params.biomes_enabled && params.biome_table_content_hash != 0) {
        FnvMixValue(hash, static_cast<u8>(1));
        FnvMixValue(hash, params.biome_table_content_hash);
    }
    // mix river params ONLY when rivers are enabled, so river presets'
    // pristine far tiles invalidate on a river-tuning change while non-river
    // worlds keep byte-identical far-tile cache keys.
    if (params.rivers_enabled) {
        FnvMixValue(hash, static_cast<u8>(2));
        FnvMixValue(hash, params.river_frequency);
        FnvMixValue(hash, params.river_pv_min);
        FnvMixValue(hash, params.river_pv_max);
        FnvMixValue(hash, params.river_depth);
        FnvMixValue(hash, params.river_max_carve);
    }
    //  mix lake params ONLY when lakes are enabled (byte-zero drift off).
    if (params.lakes_enabled) {
        FnvMixValue(hash, static_cast<u8>(4));
        FnvMixValue(hash, kLakeWorldgenVersion);
        FnvMixValue(hash, params.lake_frequency);
        FnvMixValue(hash, params.lake_threshold);
        FnvMixValue(hash, params.lake_depth);
        FnvMixValue(hash, params.lake_max_carve);
        FnvMixValue(hash, params.lake_bank_offset);
    }
    //  per-biome relief modulation (only when enabled).
    if (params.biome_relief_enabled) {
        FnvMixValue(hash, static_cast<u8>(5));
        FnvMixValue(hash, params.biome_relief_strength);
    }
    //  cliff terracing (only when enabled).
    if (params.cliffs_enabled) {
        FnvMixValue(hash, static_cast<u8>(6));
        FnvMixValue(hash, params.cliff_frequency);
        FnvMixValue(hash, params.cliff_threshold);
        FnvMixValue(hash, params.cliff_step);
    }
    // crowns and river terraces: mixed ONLY when enabled, so every other world keeps its key.
    if (params.crown_height_m > 0.0f) {
        FnvMixValue(hash, static_cast<u8>(7));
        FnvMixValue(hash, params.crown_height_m);
        FnvMixValue(hash, params.crown_start);
        FnvMixValue(hash, params.crown_frequency);
        FnvMixValue(hash, params.crown_sharpness);
    }
    if (params.rivers_enabled && params.river_terrace_step_m > 0.0f) {
        FnvMixValue(hash, static_cast<u8>(8));
        FnvMixValue(hash, params.river_terrace_step_m);
        FnvMixValue(hash, params.river_terrace_min_influence);
        FnvMixValue(hash, params.river_terrace_riser);
    }
    // mix the structure template content hash ONLY when structures are
    // enabled, so structure presets' pristine far tiles invalidate on a template
    // change while non-structure worlds keep byte-identical far-tile cache keys.
    if (params.structures_enabled && params.structures_content_hash != 0) {
        FnvMixValue(hash, static_cast<u8>(3));
        FnvMixValue(hash, params.structures_content_hash);
    }
    // Shaping is unconditional after the cave_style/shaping_enabled retirement.
    // Hash every control frequency and spline so pristine tiles invalidate on edits.
    // Canonical spline encoding: uint64 count, then ordered IEEE input/output bits.

    FnvMixValue(hash, static_cast<u8>(4)); // marker 0x05 (4th conditional block)
    FnvMixValue(hash, params.continentalness_frequency);
    FnvMixValue(hash, params.erosion_frequency);
    FnvMixValue(hash, params.peaks_frequency);
    FnvMixValue(hash, params.peaks_amplitude);
    FnvMixValue(hash, params.domain_warp_amplitude);
    FnvMixValue(hash, params.domain_warp_frequency);
    const auto mix_spline = [&hash](const std::vector<std::array<float, 2>>& spline) {
        FnvMixValue(hash, static_cast<std::uint64_t>(spline.size()));
        for (const std::array<float, 2>& cp : spline) {
            FnvMixValue(hash, cp[0]);
            FnvMixValue(hash, cp[1]);
        }
    };
    mix_spline(params.continental_spline);
    mix_spline(params.erosion_spline);
    mix_spline(params.peaks_spline);

    // mix the hydraulic-relief params ONLY when hydro is enabled, so a
    // relief-tuning change invalidates shaped presets' pristine far-LOD tiles.
    // Disabled worlds skip the block (byte-stable cache key). marker 0x06.
    if (params.hydro_enabled) {
        FnvMixValue(hash, static_cast<u8>(5)); // marker 0x06 (5th conditional block)
        FnvMixValue(hash, kHydraulicErosionWorldgenVersion);
        FnvMixValue(hash, params.hydro_iterations);
        FnvMixValue(hash, params.hydro_cell_size_m);
        FnvMixValue(hash, params.hydro_talus_height);
        FnvMixValue(hash, params.hydro_thermal_rate);
        FnvMixValue(hash, params.hydro_rain_per_sweep);
        FnvMixValue(hash, params.hydro_solubility);
        FnvMixValue(hash, params.hydro_deposition);
        FnvMixValue(hash, params.hydro_evaporation);
        FnvMixValue(hash, params.hydro_sediment_capacity);
        FnvMixValue(hash, params.hydro_max_offset);
    }
    // mix surface-break params ONLY when enabled, so dolines/cave-mouths
    // tuning invalidates pristine far-LOD tiles. Disabled worlds skip the block
    // (byte-stable cache key -> byte-zero drift). marker 0x07.
    if (params.surface_breaks_enabled) {
        FnvMixValue(hash, static_cast<u8>(6)); // marker 0x07 (6th conditional block)
        FnvMixValue(hash, params.surface_break_density);
        FnvMixValue(hash, params.feature_cell_size);
        FnvMixValue(hash, params.max_feature_radius);
        FnvMixValue(hash, params.carve_smoothness);
        FnvMixValue(hash, params.entrance_min_cap);
    }
    // Crease relief only when enabled, so every other world keeps its cache key.
    if (params.ridge_amplitude > 0.0f || params.gorge_depth > 0.0f) {
        FnvMixValue(hash, static_cast<u8>(7));
        FnvMixValue(hash, params.ridge_amplitude);
        FnvMixValue(hash, params.ridge_frequency);
        FnvMixValue(hash, params.ridge_width);
        FnvMixValue(hash, params.ridge_variation);
        FnvMixValue(hash, params.gorge_depth);
        FnvMixValue(hash, params.gorge_frequency);
        FnvMixValue(hash, params.gorge_width);
        FnvMixValue(hash, params.gorge_variation);
        FnvMixValue(hash, params.crease_onset);
    }
    return hash;
}

u64 ComputeFarLodTileHash(const FarLodTile& tile) {
    u64 hash = kFnvOffsetBasis;
    FnvMixValue(hash, static_cast<u8>(tile.tier));
    FnvMixValue(hash, tile.rx);
    FnvMixValue(hash, tile.rz);
    FnvMixValue(hash, tile.samples_per_side);
    const std::size_t count = tile.sample_count();
    for (std::size_t i = 0; i < count; ++i) {
        FnvMixValue(hash, tile.height_q[i]);
        FnvMixValue(hash, tile.material[i]);
        FnvMixValue(hash, tile.flags[i]);
    }

    // v0.3.0 retires the zero-brick shortcut: FSD3 metadata always participates.
    FnvMix(hash, kFarLodPayloadMagic.data(), kFarLodPayloadMagic.size());
    FnvMixValue(hash, kFarLodPayloadVersion);
    FnvMixValue(hash, tile.params_hash);
    FnvMixValue(hash, static_cast<u8>(tile.edited));
    FnvMixValue(hash, static_cast<u64>(tile.sdf_bricks.size()));
    const std::size_t samples_per_brick = FarLodSdfBrickSampleCount(tile.tier);
    for (std::size_t brick = 0; brick < tile.sdf_bricks.size(); ++brick) {
        const FarLodSdfBrickDescriptor& descriptor = tile.sdf_bricks[brick];
        FnvMixValue(hash, descriptor.local_chunk_x);
        FnvMixValue(hash, descriptor.local_chunk_z);
        FnvMixValue(hash, static_cast<u8>(descriptor.source_kind));
        FnvMixValue(hash, descriptor.reserved);
        FnvMixValue(hash, descriptor.chunk_y);
        FnvMixValue(hash, descriptor.revision);
        FnvMixValue(hash, descriptor.payload_crc32);
        const std::size_t offset = brick * samples_per_brick;
        for (std::size_t sample = 0; sample < samples_per_brick; ++sample) {
            FnvMixValue(hash, tile.sdf_density_q[offset + sample]);
            FnvMixValue(hash, tile.sdf_material[offset + sample]);
        }
    }
    return hash;
}

FarLodTile BuildPristineFarLodTile(const Systems::SHIELD_WorldSystem& world_system,
                                   FarLodTier tier,
                                   i32 rx,
                                   i32 rz,
                                   u64 params_hash) {
    FarLodTile tile;
    tile.tier = tier;
    tile.rx = rx;
    tile.rz = rz;
    tile.samples_per_side = FarLodSamplesPerSide(tier);
    tile.params_hash = params_hash;
    tile.edited = false;

    const std::size_t count = tile.sample_count();
    tile.height_q.resize(count);
    tile.material.resize(count);
    tile.flags.resize(count);

    const int step = FarLodSampleStepMeters(tier);
    const float origin_x = static_cast<float>(rx) * static_cast<float>(kFarLodRegionSizeMeters);
    const float origin_z = static_cast<float>(rz) * static_cast<float>(kFarLodRegionSizeMeters);
    const u32 n = tile.samples_per_side;

    // Batch-friendly row-major sweep (z rows, x fastest), matching the
    // sample-array layout exactly.
    std::size_t index = 0;
    for (u32 z = 0; z < n; ++z) {
        const float world_z = origin_z + static_cast<float>(z * static_cast<u32>(step));
        for (u32 x = 0; x < n; ++x, ++index) {
            const float world_x = origin_x + static_cast<float>(x * static_cast<u32>(step));
            // coarse sampler anti-aliases the river
            // carve over the tile's sample step so a sub-step-width channel no
            // longer aliases into an isolated deep notch (the FarLodHorizon
            // sliver). Non-river worlds are byte-identical (the coarse path
            // falls through to GetTerrainHeightAt).
            const float height = world_system.GetTerrainHeightAtCoarse(world_x, world_z, step);
            tile.height_q[index] = QuantizeFarLodHeight(height);
            // The same surface classification the coarse chunk mesher uses,
            // so the far field matches the live field at the seam.
            tile.material[index] = static_cast<u8>(
                MarchingCubes::TerrainSurfaceMaterialAt(world_system, world_x, world_z, height));
            tile.flags[index] = height < SEA_LEVEL ? kFarLodSampleFlagWater : 0u;
        }
    }
    return tile;
}

namespace {

FarLodSdfReduceResult ReduceChunkSdfIntoTile(FarLodTile& tile,
                                             const FarLodSdfSnapshot& snapshot,
                                             std::string* error,
                                             bool validate_tile) {
    const std::size_t source_side_x = static_cast<std::size_t>(CHUNK_SIZE_X) + 1u;
    const std::size_t source_side_y = static_cast<std::size_t>(CHUNK_SIZE_Y) + 1u;
    const std::size_t source_side_z = static_cast<std::size_t>(CHUNK_SIZE_Z) + 1u;
    const std::size_t source_count = source_side_x * source_side_y * source_side_z;
    if (source_side_x != 17u || source_side_y != 17u || source_side_z != 17u ||
        snapshot.sdf_data.size() != source_count) {
        if (error)
            *error = "far-LOD SDF reduction requires an exact 17^3 lattice";
        return FarLodSdfReduceResult::Error;
    }
    if (!snapshot.material_data.empty() && snapshot.material_data.size() != source_count) {
        if (error)
            *error = "far-LOD SDF material lattice is neither empty nor 17^3";
        return FarLodSdfReduceResult::Error;
    }
    if (!IsValidSourceKind(snapshot.source_kind)) {
        if (error)
            *error = "far-LOD SDF snapshot has an invalid source kind";
        return FarLodSdfReduceResult::Error;
    }
    const int chunks_per_region = kFarLodRegionSizeMeters / CHUNK_SIZE_X;
    if (FloorDiv(snapshot.coords.x, chunks_per_region) != tile.rx ||
        FloorDiv(snapshot.coords.z, chunks_per_region) != tile.rz) {
        if (error)
            *error = "far-LOD SDF snapshot lies outside the tile home region";
        return FarLodSdfReduceResult::Error;
    }
    std::string tile_error;
    if (validate_tile && !ValidateTileStreams(tile, &tile_error)) {
        if (error)
            *error = tile_error;
        return FarLodSdfReduceResult::Error;
    }

    const int step = FarLodSampleStepMeters(tile.tier);
    const std::size_t samples_per_brick = FarLodSdfBrickSampleCount(tile.tier);
    std::vector<i16> density_q;
    std::vector<u8> material;
    density_q.reserve(samples_per_brick);
    material.reserve(samples_per_brick);
    for (int z = 0; z <= CHUNK_SIZE_Z; z += step) {
        for (int y = 0; y <= CHUNK_SIZE_Y; y += step) {
            for (int x = 0; x <= CHUNK_SIZE_X; x += step) {
                const std::size_t source_index =
                    static_cast<std::size_t>(x) + static_cast<std::size_t>(y) * source_side_x +
                    static_cast<std::size_t>(z) * source_side_x * source_side_y;
                const float density = snapshot.sdf_data[source_index];
                if (!std::isfinite(density)) {
                    if (error)
                        *error = "far-LOD SDF snapshot contains a non-finite density";
                    return FarLodSdfReduceResult::Error;
                }
                density_q.push_back(QuantizeFarLodSdf(density));
                material.push_back(snapshot.material_data.empty()
                                       ? kFarLodMaterialAnalytic
                                       : snapshot.material_data[source_index]);
            }
        }
    }

    FarLodSdfBrickDescriptor descriptor;
    descriptor.local_chunk_x = static_cast<u8>(snapshot.coords.x - tile.rx * chunks_per_region);
    descriptor.local_chunk_z = static_cast<u8>(snapshot.coords.z - tile.rz * chunks_per_region);
    descriptor.source_kind = snapshot.source_kind;
    descriptor.chunk_y = snapshot.coords.y;
    descriptor.revision = snapshot.revision;
    descriptor.payload_crc32 = Crc32(density_q.data(), material.data(), samples_per_brick);

    const auto found =
        std::lower_bound(tile.sdf_bricks.begin(), tile.sdf_bricks.end(), descriptor, BrickLess);
    const std::size_t insert_index = static_cast<std::size_t>(found - tile.sdf_bricks.begin());
    if (found != tile.sdf_bricks.end() && SameBrickKey(*found, descriptor)) {
        const std::size_t payload_offset = insert_index * samples_per_brick;
        const bool same_payload =
            found->payload_crc32 == descriptor.payload_crc32 &&
            std::equal(density_q.begin(),
                       density_q.end(),
                       tile.sdf_density_q.begin() + static_cast<std::ptrdiff_t>(payload_offset)) &&
            std::equal(material.begin(),
                       material.end(),
                       tile.sdf_material.begin() + static_cast<std::ptrdiff_t>(payload_offset));
        if (same_payload && (found->source_kind == descriptor.source_kind ||
                             found->source_kind == FarLodBrickSourceKind::Authoritative)) {
            return FarLodSdfReduceResult::Unchanged;
        }

        // Persisted far revisions outlive the process-local Chunk revision.
        // A current owner-thread authoritative snapshot is therefore the source
        // of truth even when its post-reload counter is numerically lower. Keep
        // the far descriptor monotonic by advancing from the persisted value.
        if (descriptor.source_kind == FarLodBrickSourceKind::Authoritative) {
            const u32 next_revision = found->revision == std::numeric_limits<u32>::max()
                                          ? found->revision
                                          : found->revision + 1u;
            descriptor.revision = std::max(descriptor.revision, next_revision);
        } else {
            if (found->source_kind == FarLodBrickSourceKind::Authoritative ||
                found->revision >= descriptor.revision) {
                return FarLodSdfReduceResult::Unchanged;
            }
        }
        *found = descriptor;
        std::copy(density_q.begin(),
                  density_q.end(),
                  tile.sdf_density_q.begin() + static_cast<std::ptrdiff_t>(payload_offset));
        std::copy(material.begin(),
                  material.end(),
                  tile.sdf_material.begin() + static_cast<std::ptrdiff_t>(payload_offset));
        tile.edited = tile.edited || descriptor.source_kind == FarLodBrickSourceKind::Authoritative;
        return FarLodSdfReduceResult::Replaced;
    }

    tile.sdf_bricks.insert(found, descriptor);
    tile.sdf_density_q.insert(tile.sdf_density_q.begin() +
                                  static_cast<std::ptrdiff_t>(insert_index * samples_per_brick),
                              density_q.begin(),
                              density_q.end());
    tile.sdf_material.insert(tile.sdf_material.begin() +
                                 static_cast<std::ptrdiff_t>(insert_index * samples_per_brick),
                             material.begin(),
                             material.end());
    tile.edited = tile.edited || descriptor.source_kind == FarLodBrickSourceKind::Authoritative;
    return FarLodSdfReduceResult::Inserted;
}

} // namespace

FarLodSdfReduceResult
ReduceChunkSdfIntoFarTile(FarLodTile& tile, const FarLodSdfSnapshot& snapshot, std::string* error) {
    return ReduceChunkSdfIntoTile(tile, snapshot, error, true);
}

FarLodSdfReduceResult ReduceChunkSdfIntoValidatedFarTile(FarLodTile& tile,
                                                         const FarLodSdfSnapshot& snapshot,
                                                         std::string* error) {
    return ReduceChunkSdfIntoTile(tile, snapshot, error, false);
}

FarLodStore::FarLodStore(std::filesystem::path save_dir)
    : m_save_dir(std::move(save_dir)) {}

u64 FarLodStore::brick_validation_count_for_testing() {
    return BrickValidationCounter().load(std::memory_order_relaxed);
}

u64 FarLodStore::tile_record_id(FarLodTier tier, i32 rx, i32 rz) {
    // Region-unique and collision-free against chunk record ids by
    // construction: chunk records and tile records never share a lod_level,
    // and the (lod_level, id) pair keys the container record.
    return Chunk::calculate_id(IVec3(rx, static_cast<int>(tier), rz));
}

namespace {

bool EncodeTile(const FarLodTile& tile,
                Persistence::FormatGate gate,
                std::string& bytes,
                std::vector<std::string>* errors) {
    std::string validation_error;
    if (!ValidateTileStreams(tile, &validation_error)) {
        PushError(errors, validation_error);
        return false;
    }
    const std::size_t count = tile.sample_count();
    const std::size_t samples_per_brick = FarLodSdfBrickSampleCount(tile.tier);
    const std::size_t header_bytes = gate.prefix_size() + 66;
    // Match the LMR1 decoder's maximum uncompressed record size.
    constexpr std::size_t kMaxPayloadBytes = Persistence::SavedInputLimits::kRegionRecordBytes;
    const std::size_t per_brick_bytes = 16 + samples_per_brick * 3;
    const std::size_t base_bytes = header_bytes + count * 4;
    if (tile.sdf_bricks.size() > std::numeric_limits<u32>::max() ||
        tile.sdf_density_q.size() > std::numeric_limits<u32>::max() / sizeof(i16) ||
        tile.sdf_material.size() > std::numeric_limits<u32>::max() ||
        tile.sdf_bricks.size() > (kMaxPayloadBytes - base_bytes) / per_brick_bytes) {
        PushError(errors, "far-LOD tile exceeds the serializable payload limit");
        return false;
    }

    std::string payload;
    payload.reserve(base_bytes + tile.sdf_bricks.size() * per_brick_bytes);
    payload.resize(gate.prefix_size());
    AppendValue(payload, static_cast<u8>(tile.tier));
    AppendValue(payload, tile.rx);
    AppendValue(payload, tile.rz);
    AppendValue(payload, tile.samples_per_side);
    AppendValue(payload, tile.params_hash);
    AppendValue(payload, static_cast<u8>(tile.edited ? 1 : 0));
    AppendValue(payload, static_cast<u32>(count));
    AppendValue(payload, static_cast<u32>(count * sizeof(u16)));
    AppendBytes(payload, tile.height_q.data(), count * sizeof(u16));
    AppendValue(payload, static_cast<u32>(count));
    AppendValue(payload, static_cast<u32>(count));
    AppendBytes(payload, tile.material.data(), count);
    AppendValue(payload, static_cast<u32>(count));
    AppendValue(payload, static_cast<u32>(count));
    AppendBytes(payload, tile.flags.data(), count);
    AppendValue(payload, static_cast<u32>(tile.sdf_bricks.size()));
    for (const FarLodSdfBrickDescriptor& descriptor : tile.sdf_bricks) {
        AppendValue(payload, descriptor.local_chunk_x);
        AppendValue(payload, descriptor.local_chunk_z);
        AppendValue(payload, static_cast<u8>(descriptor.source_kind));
        AppendValue(payload, descriptor.reserved);
        AppendValue(payload, descriptor.chunk_y);
        AppendValue(payload, descriptor.revision);
        AppendValue(payload, descriptor.payload_crc32);
    }
    AppendValue(payload, static_cast<u32>(tile.sdf_density_q.size()));
    AppendValue(payload, static_cast<u32>(tile.sdf_density_q.size() * sizeof(i16)));
    AppendBytes(payload, tile.sdf_density_q.data(), tile.sdf_density_q.size() * sizeof(i16));
    AppendValue(payload, static_cast<u32>(tile.sdf_material.size()));
    AppendValue(payload, static_cast<u32>(tile.sdf_material.size()));
    AppendBytes(payload, tile.sdf_material.data(), tile.sdf_material.size());

    Core::Crc32Accumulator crc;
    if (gate.stable())
        crc.Update(payload.data() + gate.prefix_size(), payload.size() - gate.prefix_size());
    payload.replace(
        0, gate.prefix_size(), gate.Prefix(Persistence::SaveArtifact::FarOverlay, crc.Value()));
    bytes = std::move(payload);
    return true;
}

struct FarTileLocation {
    FarLodTier tier;
    i32 rx;
    i32 rz;
    u8 flags;
};

bool DecodeTile(std::string_view payload,
                Persistence::FormatGate gate,
                const FarTileLocation* expected,
                FarLodTile& out_tile,
                std::vector<std::string>* errors) {
    FarLodTile tile;
    std::size_t offset = gate.prefix_size();
    u8 tier_byte = 0, edited_byte = 0;
    if (!payload.starts_with(kFarLodPayloadMagic)) {
        // The retired unversioned heightfield has a unique tier and exact size.
        for (const auto tier : {FarLodTier::F1, FarLodTier::F2}) {
            const auto count =
                static_cast<std::size_t>(FarLodSamplesPerSide(tier)) * FarLodSamplesPerSide(tier);
            if ((!expected || expected->tier == tier) && payload.size() == 22u + count * 4u &&
                static_cast<u8>(payload.front()) == static_cast<u8>(tier)) {
                PushError(errors,
                          gate.stable() ? Persistence::kPreStableSaveMessage
                                        : Persistence::WorldSaveService::kObsoleteWorldMessage);
                return false;
            }
        }
        PushError(errors, "corrupt or unknown far-LOD payload magic");
        return false;
    }
    std::uint32_t checksum = 0;
    const auto error = gate.ReadPrefix(Persistence::SaveArtifact::FarOverlay, payload, checksum);
    if (!error.empty()) {
        PushError(errors, error);
        return false;
    }
    if (gate.stable()) {
        if (payload.size() > Persistence::SavedInputLimits::kRegionRecordBytes) {
            PushError(errors, "far-LOD payload exceeds compatibility limit");
            return false;
        }
        Core::Crc32Accumulator crc;
        crc.Update(payload.data() + offset, payload.size() - offset);
        if (crc.Value() != checksum) {
            PushError(errors, "FSD2 payload CRC mismatch");
            return false;
        }
    }
    u32 height_count = 0, height_bytes = 0;
    u32 material_count = 0, material_bytes = 0;
    u32 flags_count = 0, flags_bytes = 0;
    u32 brick_count = 0;
    const auto fail_v2 = [&](const std::string& message) {
        PushError(errors, message);
        return false;
    };
    if (!ReadValue(payload, offset, tier_byte) || !ReadValue(payload, offset, tile.rx) ||
        !ReadValue(payload, offset, tile.rz) ||
        !ReadValue(payload, offset, tile.samples_per_side) ||
        !ReadValue(payload, offset, tile.params_hash) || !ReadValue(payload, offset, edited_byte) ||
        !ReadValue(payload, offset, height_count) || !ReadValue(payload, offset, height_bytes)) {
        return fail_v2("far-LOD FSD2 payload header is truncated or unsupported");
    }
    tile.tier = static_cast<FarLodTier>(tier_byte);
    tile.edited = edited_byte != 0;
    const auto tier = tile.tier;
    if (!IsValidFarLodTier(tier) || tile.samples_per_side != FarLodSamplesPerSide(tier) ||
        (edited_byte > 1u) ||
        (expected &&
         (tier != expected->tier || tile.rx != expected->rx || tile.rz != expected->rz ||
          tile.edited != ((expected->flags & kTileRecordFlagEdited) != 0u)))) {
        return fail_v2("far-LOD FSD2 payload header mismatch");
    }
    const std::size_t count = tile.sample_count();
    if (height_count != count || height_bytes != count * sizeof(u16) ||
        height_bytes > payload.size() - offset) {
        return fail_v2("far-LOD FSD2 height stream is invalid");
    }
    tile.height_q.resize(count);
    if (!ReadBytes(payload, offset, tile.height_q.data(), height_bytes) ||
        !ReadValue(payload, offset, material_count) ||
        !ReadValue(payload, offset, material_bytes) || material_count != count ||
        material_bytes != count || material_bytes > payload.size() - offset) {
        return fail_v2("far-LOD FSD2 material stream is invalid");
    }
    tile.material.resize(count);
    if (!ReadBytes(payload, offset, tile.material.data(), material_bytes) ||
        !ReadValue(payload, offset, flags_count) || !ReadValue(payload, offset, flags_bytes) ||
        flags_count != count || flags_bytes != count || flags_bytes > payload.size() - offset) {
        return fail_v2("far-LOD FSD2 flags stream is invalid");
    }
    tile.flags.resize(count);
    if (!ReadBytes(payload, offset, tile.flags.data(), flags_bytes) ||
        !ReadValue(payload, offset, brick_count)) {
        return fail_v2("far-LOD FSD2 brick descriptor stream is truncated");
    }
    const std::size_t samples_per_brick = FarLodSdfBrickSampleCount(tier);
    if (brick_count > std::numeric_limits<std::size_t>::max() / samples_per_brick ||
        brick_count > (payload.size() - offset) / (16u + samples_per_brick * 3u)) {
        return fail_v2("far-LOD FSD2 brick count overflows payload");
    }
    tile.sdf_bricks.resize(brick_count);
    for (FarLodSdfBrickDescriptor& descriptor : tile.sdf_bricks) {
        u8 source_kind = 0;
        if (!ReadValue(payload, offset, descriptor.local_chunk_x) ||
            !ReadValue(payload, offset, descriptor.local_chunk_z) ||
            !ReadValue(payload, offset, source_kind) ||
            !ReadValue(payload, offset, descriptor.reserved) ||
            !ReadValue(payload, offset, descriptor.chunk_y) ||
            !ReadValue(payload, offset, descriptor.revision) ||
            !ReadValue(payload, offset, descriptor.payload_crc32)) {
            return fail_v2("far-LOD FSD2 brick descriptor is truncated");
        }
        descriptor.source_kind = static_cast<FarLodBrickSourceKind>(source_kind);
    }
    u32 density_count = 0, density_bytes = 0, sdf_material_count = 0, sdf_material_bytes = 0;
    const std::size_t expected_payload_count =
        static_cast<std::size_t>(brick_count) * samples_per_brick;
    if (!ReadValue(payload, offset, density_count) || !ReadValue(payload, offset, density_bytes) ||
        density_count != expected_payload_count ||
        density_bytes != expected_payload_count * sizeof(i16) ||
        density_bytes > payload.size() - offset) {
        return fail_v2("far-LOD FSD2 density stream is invalid");
    }
    tile.sdf_density_q.resize(expected_payload_count);
    if (!ReadBytes(payload, offset, tile.sdf_density_q.data(), density_bytes) ||
        !ReadValue(payload, offset, sdf_material_count) ||
        !ReadValue(payload, offset, sdf_material_bytes) ||
        sdf_material_count != expected_payload_count ||
        sdf_material_bytes != expected_payload_count ||
        sdf_material_bytes > payload.size() - offset) {
        return fail_v2("far-LOD FSD2 SDF material stream is invalid");
    }
    tile.sdf_material.resize(expected_payload_count);
    if (!ReadBytes(payload, offset, tile.sdf_material.data(), sdf_material_bytes) ||
        offset != payload.size()) {
        return fail_v2("far-LOD FSD2 payload has trailing or truncated bytes");
    }
    std::string validation_error;
    if (!ValidateTileStreams(tile, &validation_error)) {
        return fail_v2(validation_error);
    }
    out_tile = std::move(tile);
    return true;
}

} // namespace

bool FarLodStore::save_tile(const FarLodTile& tile,
                            std::vector<std::string>* errors,
                            const Systems::SHIELD_WorldSystem* authority,
                            u64 authority_revision) const {
    const Persistence::WorldSaveService::SaveOwnership ownership;
    if (authority && authority->far_lod_authority_revision() != authority_revision)
        return false;
    if (!Persistence::WorldSaveService::validate_save(m_save_dir, errors))
        return false;
    Persistence::WorldSaveService::ContainerRecord record;
    record.id = tile_record_id(tile.tier, tile.rx, tile.rz);
    record.lod_level = static_cast<u8>(tile.tier);
    record.flags = tile.edited ? kTileRecordFlagEdited : 0u;

    if (!EncodeTile(tile, Persistence::FormatGate{}, record.payload, errors))
        return false;

    const std::filesystem::path region_file =
        Persistence::WorldSaveService::region_file_path(m_save_dir, tile.rx, tile.rz);
    return Persistence::WorldSaveService::upsert_container_records(
        ownership, region_file, {record}, errors);
}

bool FarLodStore::decode_payload(const std::string& payload,
                                 FarLodTier tier,
                                 i32 rx,
                                 i32 rz,
                                 u8 record_flags,
                                 FarLodTile& out_tile,
                                 std::vector<std::string>* errors) {
    if constexpr (!Persistence::FormatGate{}.stable())
        out_tile = {};
    const FarTileLocation expected{tier, rx, rz, record_flags};
    return DecodeTile(payload, Persistence::FormatGate{}, &expected, out_tile, errors);
}

bool FarLodStore::load_tile(FarLodTier tier,
                            i32 rx,
                            i32 rz,
                            u64 expected_params_hash,
                            FarLodTile& out_tile,
                            std::vector<std::string>* errors) const {
    if constexpr (!Persistence::FormatGate{}.stable())
        out_tile = {};
    if (!IsValidFarLodTier(tier)) {
        PushError(errors, "far-LOD load requested an invalid tier");
        return false;
    }
    const std::filesystem::path region_file =
        Persistence::WorldSaveService::region_file_path(m_save_dir, rx, rz);

    std::vector<Persistence::WorldSaveService::ContainerRecord> records;
    if (!Persistence::WorldSaveService::read_container_records(region_file, records, errors)) {
        return false;
    }

    const u64 wanted_id = tile_record_id(tier, rx, rz);
    for (const auto& record : records) {
        if (record.lod_level != static_cast<u8>(tier) || record.id != wanted_id) {
            continue;
        }

        FarLodTile tile;
        if (!decode_payload(record.payload, tier, rx, rz, record.flags, tile, errors)) {
            return false;
        }
        const bool has_authoritative_brick =
            std::any_of(tile.sdf_bricks.begin(),
                        tile.sdf_bricks.end(),
                        [](const FarLodSdfBrickDescriptor& descriptor) {
                            return descriptor.source_kind == FarLodBrickSourceKind::Authoritative;
                        });
        if (!has_authoritative_brick && tile.params_hash != expected_params_hash) {
            return false;
        }
        out_tile = std::move(tile);
        return true;
    }
    return false; // clean miss
}

AsyncFarLodStore::AsyncFarLodStore()
    : m_worker(&AsyncFarLodStore::run, this) {}

AsyncFarLodStore::~AsyncFarLodStore() {
    close();
}

bool AsyncFarLodStore::enqueue(const std::filesystem::path& save_dir,
                               FarLodTile&& tile,
                               const Systems::SHIELD_WorldSystem* authority,
                               u64 authority_revision) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closing || save_dir.empty() || m_diagnostics.pending >= kMaxPendingSaves)
        return false;
    m_queue.push_back(Save{.save_dir = save_dir,
                           .tile = std::move(tile),
                           .authority = authority,
                           .authority_revision = authority_revision});
    ++m_diagnostics.pending;
    m_ready.notify_one();
    return true;
}

void AsyncFarLodStore::flush() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_drained.wait(lock, [this] { return m_diagnostics.pending == 0; });
}

void AsyncFarLodStore::close() {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_closing = true;
    }
    m_ready.notify_one();
    if (m_worker.joinable())
        m_worker.join();
}

AsyncFarLodStore::Diagnostics AsyncFarLodStore::diagnostics() const {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_diagnostics;
}

void AsyncFarLodStore::run() {
    for (;;) {
        Save save;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_ready.wait(lock, [this] { return m_closing || !m_queue.empty(); });
            if (m_queue.empty()) {
                m_diagnostics.closed = true;
                return;
            }
            save = std::move(m_queue.front());
            m_queue.pop_front();
        }
        bool saved = false;
        try {
            // save_tile checks the captured revision under its single ownership
            // and passes that ownership through the record merge/publication.
            saved = FarLodStore(save.save_dir)
                        .save_tile(save.tile, nullptr, save.authority, save.authority_revision);
        } catch (const std::exception&) {
            // Derived bytes are a cache. Failure never invalidates live geometry
            // or escapes the worker; shutdown still drains all accepted work.
            saved = false;
        }
        // Release the payload before advertising the drain boundary.
        save = {};
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (saved)
                ++m_diagnostics.saved;
            else
                ++m_diagnostics.failed;
            --m_diagnostics.pending;
            if (m_diagnostics.pending == 0)
                m_drained.notify_all();
        }
    }
}

} // namespace Luminumbra::World

namespace Luminumbra::Persistence {

std::string SaveFormatRegistry::EncodeFar(const World::FarLodTile& tile, std::string& bytes) const {
    if (auto error = gate_.CheckVersion(gate_.version); !error.empty())
        return error;
    std::vector<std::string> errors;
    if (!World::EncodeTile(tile, gate_, bytes, &errors))
        return errors.front();
    return {};
}

std::string SaveFormatRegistry::DecodeFar(std::string_view bytes, World::FarLodTile& tile) const {
    std::vector<std::string> errors;
    if (!World::DecodeTile(bytes, gate_, nullptr, tile, &errors))
        return errors.front();
    return {};
}

} // namespace Luminumbra::Persistence
