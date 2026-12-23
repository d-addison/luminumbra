#pragma once

// Biome selection table for the deterministic runtime contract.
//
// BiomeTable::lookup resolves the first match. BiomeTable::blend also
// estimates distance to the nearest change of winner. The climate ranges
// and surface material palettes are GAME DATA loaded from
// data/common/biomes.json (engine/game split: the engine never names a
// concrete biome). The five climate dimensions REUSE the existing +3/+4/+5
// shaping control noises (continentalness/erosion/peaks-valleys) and add the
// +8 temperature / +9 humidity climate noises.
//
// Selection contract:
//   - climate ranges are [min, max) in the normalized noise domain [-1, 1];
//     an absent dimension matches the full span;
//   - overlapping ranges resolve FIRST-MATCH in declaration order (documented);
//   - a column matching no biome row yields kNoBiome (255), and the caller
//     falls back to the legacy single-material classifier.
//
// Determinism: ComputeContentHash is an fnv1a64 over the CANONICALIZED table
// (id, quantized climate ranges, palette material ids, optional environment)
// in declaration order, followed by any positive blend width. The world
// mixes this hash into ComputeTerrainParamsHash so
// pristine far-LOD tiles self-invalidate when the table content changes.

#include "../../../include/luminumbra/core/Types.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "BiomeAtmosphere.h"
#include "WorldgenFileReader.h"

namespace Luminumbra::World {

class MaterialRegistry;
struct StructureTemplatePool;

// Part names are local to a kit, piece names to a structure type.
struct CultureKit {
    std::string key;
    std::string kit_id;
    std::map<std::string, std::set<std::string>> structures;
    std::set<std::string> props;
    std::set<std::string> items;
};

// Sentinel: the column matched no authored biome.
constexpr u8 kNoBiome = 255u;

// Components follow lookup order. Rates are local climate change per horizontal metre.
using BiomeClimate = std::array<float, 5>;
struct BiomeClimateSample {
    BiomeClimate values{};
    BiomeClimate rates{};
};

struct BiomeBlend {
    u8 primary = kNoBiome;
    u8 neighbor = kNoBiome;
    float neighbor_weight = 0;
    float density = 0;

    u8 choose(float unit) const {
        return unit < neighbor_weight ? neighbor : primary;
    }
};

// One climate dimension range, [min, max) in the normalized noise domain.
struct BiomeClimateRange {
    float min = -1.0f;
    float max = 1.0f;

    bool contains(float value) const {
        // Inclusive-min, exclusive-max, except the domain ceiling 1.0 is
        // inclusive so a value sitting exactly at the top of the noise range
        // still resolves a biome.
        return value >= min && (value < max || (max >= 1.0f && value <= max));
    }
};

// Surface material palette: which MaterialType id is laid at the top of the
// column, just below it (filler), deeper (depth), and below the waterline.
struct BiomeSurfacePalette {
    u8 top = static_cast<u8>(MaterialType::Grass);
    u8 filler = static_cast<u8>(MaterialType::Soil);
    u8 depth = static_cast<u8>(MaterialType::Stone);
    u8 underwater = static_cast<u8>(MaterialType::Sand);
};

// per-biome environmental-audio reverb. Consumed by the client
// EnvironmentalAudioSystem to set the listener's reverb profile by biome. The
// preset name is game-authored (the engine treats it as an opaque label); the
// numeric wet/dry/decay drive the audio environment directly. When
// override_estimate is true, these authored values win over the acoustic
// environment estimator to preserve a stylised biome sound.
struct BiomeReverb {
    std::string preset = "open_field";
    float wet = 0.2f;
    float dry = 0.8f;
    float decay = 1.0f;
    bool override_estimate = false;
};

// Per-biome vegetation and cover, consumed by the render-side foliage scatter
// density. The scatter names are game-authored keys resolved by the client.
// Like reverb, vegetation is RENDER/CLIENT-only and is
// DELIBERATELY NOT mixed into compute_content_hash (the content hash gates the
// terrain far-LOD cache; foliage is render-only and must not invalidate tiles or
// perturb world_hash).
struct BiomeVegetation {
    float density = 0.0f;             // [0,1] cover fraction driving the foliage scatter
    std::vector<std::string> scatter; // opaque archetype labels (game content)
};

struct BiomeDefinition {
    u8 id = kNoBiome;
    std::string name;
    BiomeClimateRange continentalness;
    BiomeClimateRange erosion;
    BiomeClimateRange peaks_valleys;
    BiomeClimateRange temperature;
    BiomeClimateRange humidity;
    BiomeSurfacePalette palette;
    BiomeReverb reverb;
    BiomeVegetation vegetation;
    BiomeAtmosphere atmosphere;
    std::set<std::string> ambient_sounds;
};

class BiomeTable {
public:
    // Loads and parses data/common/biomes.json. On any structural error the
    // result is empty and errors carries human-readable messages. Unknown
    // keys emit
    // warnings, never errors (loader discipline matches TerrainPresetLoader).
    static BiomeTable Load(const std::filesystem::path& table_path,
                           const WorldgenFileReader& read_file = ReadWorldgenFile);

    // Opt-in name resolution, including custom materials and all base names.
    // Load retains its legacy name set. Only resolved palette bytes are hashed;
    // registry metadata is not a simulation identity or save-format extension.
    static BiomeTable LoadWithRegistry(const std::filesystem::path& table_path,
                                       const MaterialRegistry& registry,
                                       const WorldgenFileReader& read_file = ReadWorldgenFile);

    // Resolve all references before publishing a snapshot. The reader takes data-root
    // relative paths. Invalid documents throw invalid_argument without changing the table.
    void BindCultures(const std::string& path,
                      std::span<const StructureTemplatePool> pools,
                      const WorldgenFileReader& read_relative);
    bool has_cultures() const {
        return m_cultures != nullptr;
    }
    bool knows_culture(const std::string& key) const;
    // Null means unrestricted, including unmatched and unbound rows.
    const CultureKit* culture_for(u8 biome_id) const;
    bool allows_item(u8 biome_id, const std::string& item) const {
        const auto* culture = culture_for(biome_id);
        return !culture || culture->items.contains(item);
    }

    bool ok() const {
        return m_ok;
    }
    bool empty() const {
        return m_biomes.empty();
    }
    std::size_t size() const {
        return m_biomes.size();
    }
    const std::vector<BiomeDefinition>& biomes() const {
        return m_biomes;
    }
    const std::vector<std::string>& errors() const {
        return m_errors;
    }
    const std::vector<std::string>& warnings() const {
        return m_warnings;
    }

    // First-match biome lookup. Returns kNoBiome (255) when no row matches.
    u8 lookup(float continentalness,
              float erosion,
              float peaks_valleys,
              float temperature,
              float humidity) const;

    // Full transition width, centred on the first-match boundary.
    float blend_width_m() const {
        return m_blend_width_m;
    }
    BiomeBlend blend(const BiomeClimateSample& climate) const;
    u8 surface_biome(const BiomeBlend& sample, int seed, float x, float z) const;

    bool has_environment() const {
        return m_has_environment;
    }
    BiomeAtmosphere atmosphere(const BiomeBlend& sample) const;
    std::map<std::string, float> ambient_mix(const BiomeBlend& sample) const;

    // Palette for a biome id; returns the default palette for kNoBiome / any
    // unknown id so callers never need a separate guard.
    const BiomeSurfacePalette& palette_for(u8 biome_id) const;

    // reverb profile for a biome id; returns the default profile for
    // kNoBiome / any unknown id so callers never need a separate guard.
    const BiomeReverb& reverb_for(u8 biome_id) const;

    //  vegetation/cover for a biome id; returns the default (zero
    // density) for kNoBiome / any unknown id. Render-only (foliage scatter).
    const BiomeVegetation& vegetation_for(u8 biome_id) const;

    // Biome NAME for an id (e.g. "wetland"); "none" for kNoBiome / unknown ids.
    // Used to match creature species' biome lists to the local biome at spawn.
    const std::string& name_for(u8 biome_id) const;

    // fnv1a64 over the canonicalized table content (see header note).
    u64 content_hash() const {
        return m_content_hash;
    }

private:
    static BiomeTable LoadImpl(const std::filesystem::path& table_path,
                               const WorldgenFileReader& read_file,
                               const MaterialRegistry* registry);
    struct Cultures;
    std::shared_ptr<const Cultures> m_cultures;
    std::vector<BiomeDefinition> m_biomes;
    float m_blend_width_m = 0;
    bool m_has_environment = false;
    const BiomeDefinition* definition(u8 id) const;
    // id -> index into m_biomes (255 entries, kNoBiome means absent). Built at
    // load time so palette_for is O(1).
    std::array<u8, 256> m_id_to_index{};
    BiomeSurfacePalette m_default_palette{};
    BiomeReverb m_default_reverb{};
    BiomeVegetation m_default_vegetation{};
    std::vector<std::string> m_errors;
    std::vector<std::string> m_warnings;
    u64 m_content_hash = 0;
    bool m_ok = false;

    void rebuild_index();
    u64 compute_content_hash() const;
};

} // namespace Luminumbra::World
