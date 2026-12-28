#pragma once

// the one canonical world-preset parser. Replaces the four duplicate
// parsers that previously lived in GameSession.cpp,
// worldgen_layer_snapshots_test.cpp, runtime_world_visual_validation_test.cpp
// and initial_world_loading_perf_test.cpp.
//
// Consumed parameters land in Systems::TerrainGenParams. Shaping is always
// applied; an absent terrain.shaping block uses the default shaping parameters.
// Biome and feature blocks retain their content controls. Unknown keys warn;
// retired algorithm selectors are errors.

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "../systems/SHIELD_WorldSystem.h" // Systems::TerrainGenParams
#include "WorldgenFileReader.h"

namespace Luminumbra::world {

// Explicit preset revisions must match the current algorithm contract.
inline constexpr std::int64_t kTerrainPresetSchemaRevision = 9;
inline constexpr std::int64_t kMinTerrainPresetSchemaRevision = 6;
// Revision 10 adds crowns (terrain.shaping.crown_*) and river terraces (features.river_terrace_*).
// A preset that uses neither keeps its revision 9 identity bytes, so every existing world is
// unchanged; a preset that uses either must declare revision 10, which older readers refuse
// instead of generating the same world without the new relief.
inline constexpr std::int64_t kLandformsPresetSchemaRevision = 10;
// Keep historical canonical identity bytes at revision 7. Revision 8 gates the
// complete activation/material sampling contract against older readers.
inline constexpr std::int64_t kHistoricalTerrainPresetIdentityRevision = 7;

// generation_params.terrain.shaping — reserved keys pinned by
// (spline points
// are monotone piecewise-linear control points, [input, output] pairs).
struct TerrainShapingPreset {
    bool present = false; // block existed in the preset file
    float continentalness_frequency = 0.0008f;
    float erosion_frequency = 0.0015f;
    float peaks_frequency = 0.004f;
    float peaks_amplitude = 90.0f;
    float domain_warp_amplitude = 30.0f;
    float domain_warp_frequency = 0.006f;
    float ridge_amplitude = 0.0f;
    float ridge_frequency = 0.0012f;
    float ridge_width = 0.5f;
    float ridge_variation = 0.0f;
    float gorge_depth = 0.0f;
    float gorge_frequency = 0.0010f;
    float gorge_width = 0.4f;
    float gorge_variation = 0.0f;
    float crease_onset = -0.2f;
    std::vector<std::array<float, 2>> continental_spline;
    std::vector<std::array<float, 2>> erosion_spline;
    std::vector<std::array<float, 2>> peaks_spline;
    // Crowns above the saturated peaks spline; 0 metres means off.
    float crown_height_m = 0.0f;
    float crown_start = 0.62f;
    float crown_frequency = 0.006f;
    int crown_sharpness = 2;
};

// Steepness index of one crease term: size (crest rise or floor depth, metres) times
// noise frequency over belt width. The steepest face of a belt is about 2 (crest) or
// 2.1 (gorge wall) times this index times the gradient of the belt noise, which is of
// order one to three. Past the limit below the faces stand as walls over most of a
// belt's width, so the loader warns; the cross-setting bound is measured on the
// finished map by mountain_probe (--require-walkable). The mountain candidates stay below 0.25.
inline constexpr float kCreaseSlopeIndexWarn = 1.0f;
inline float CreaseSlopeIndex(float size, float frequency, float width) {
    return size * frequency / std::max(width, 1e-3f);
}

// generation_params.biomes. A preset opts INTO biomes by naming a
// table: "biomes": {"table": "common/biomes.json"}. The table path is relative
// to the data/ root and resolved to an absolute path against the preset's
// location at load time (presets live at <root>/worlds/atlas/presets/, data at
// <root>/data/). Revision 7 supplies the shipped table when omitted; revision 6
// keeps historical omission semantics. An explicit empty table always disables biomes.
struct TerrainBiomesPreset {
    bool present = false;
    bool enabled = true;                      // a non-empty "table" was supplied
    std::string table = "common/biomes.json"; // verbatim relative path from the preset
    std::string resolved_table_path;          // absolute UTF-8 path handed to TerrainGenParams
    std::string culture_table;                // optional data-root-relative culture bindings
    float temperature_frequency = 0.005f;
    float humidity_frequency = 0.005f;
    bool relief_enabled = true; //  temperature-driven ridge scaling
    float relief_strength = 0.45f;
};

// generation_params.features flags beyond the cave params consumed through
// TerrainGenParams.
struct TerrainFeaturesPreset {
    bool present = false;
    bool rivers_enabled = true;
    bool structures_enabled = true;
};

// generation_params.terrain.hydro: hydraulic/thermal relief. A preset
// opts in with "hydro": {"enabled": true,...}. Defaults mirror
// TerrainGenParams' hydro_* defaults so a bare {"enabled": true} works.
struct TerrainHydroPreset {
    bool present = false;
    bool enabled = true;
    int iterations = 24;
    float cell_size_m = 8.0f;
    float talus_height = 1.2f;
    float thermal_rate = 0.5f;
    float rain_per_sweep = 0.02f;
    float solubility = 0.10f;
    float deposition = 0.10f;
    float evaporation = 0.20f;
    float sediment_capacity = 0.40f;
    float max_offset = 24.0f;
};

struct TerrainPresetExtras {
    TerrainShapingPreset shaping;
    TerrainBiomesPreset biomes;
    TerrainFeaturesPreset features;
    TerrainHydroPreset hydro;
};

// Folders below data_root that a game registers for its world generation content.
// They are part of the preset identity, so a shipped game must keep them stable.
// Absolute paths and ".." are refused. The defaults are the composed game's layout.
struct WorldgenContentRoots {
    std::string structures = "common/structures";
    std::string species = "common/creatures/species"; // empty: the game has no species
    bool operator==(const WorldgenContentRoots&) const = default;
};

struct TerrainPresetLoadResult {
    bool ok = false;
    // FNV-1a-64 of canonical resolved preset JSON and a sorted manifest of
    // logical data_root-relative paths, exact-byte file hashes and loader outcomes.
    std::string preset_content_hash;
    // params.worldgen_dependencies retains the loaded objects and manifest that
    // this identity describes, including absent/rejected-input fallback decisions.
    Systems::TerrainGenParams params;
    TerrainPresetExtras extras;
    std::vector<std::string> errors;
    std::vector<std::string> warnings; // unknown-key reports (also logged)
};

// Fill omitted feature choices using the declared revision (unversioned presets use
// historical revision 6). Explicit false and an empty biome table remain authoritative.
nlohmann::json ResolveTerrainPresetDefaults(const nlohmann::json& preset);

enum class TerrainPresetUse {
    Historical,
    NewWorld
};
// Resolve before hashing, saving or adopting parameters. Explicit selectors are
// authoritative. Historical omission means revision 1 and stays absent to retain
// existing identity bytes; new-world omission selects revision 3. Revision 2
// carries schema 8, which older preset readers refuse; revision 1 uses schema 7
// after materializing the original defaults. Safe to apply repeatedly.
nlohmann::json ResolveEffectivePreset(const nlohmann::json& preset,
                                      TerrainPresetUse use = TerrainPresetUse::Historical);

// Identity bytes: effective preset, schema 7 for historical sampling or schema 8
// for revision 2 or 9 for revision 3, sorted object keys, compact JSON, ASCII escapes and
// locale-independent binary64 numbers.
// No filesystem paths derived from data_root or provenance enter this form.
std::string CanonicalResolvedTerrainPresetJson(const nlohmann::json& preset);
// Identity with an empty dependency manifest (for dependency-free presets/fixtures).
// Runtime callers must use the loader's preset_content_hash to bind resolved files.
std::string TerrainPresetContentHash(const nlohmann::json& preset);

// Loads and validates a world preset JSON file. Validation contract matches
// the historical GameSession parser: generation_params, terrain and features
// must be objects, the six terrain noise fields must be numeric and
// caves_enabled/cave_frequency must be present and typed. On any error the
// result carries ok=false and human-readable messages; params/extras are only
// meaningful when ok=true. Absent biome tables use legacy classification; present
// tables must be readable and valid. Enabled structure pools must exist.
// Runtime callers supply data_root independently of the preset's storage location.
TerrainPresetLoadResult LoadTerrainPreset(const std::filesystem::path& preset_path,
                                          const std::filesystem::path& data_root,
                                          const std::stop_token& stop = {});
TerrainPresetLoadResult LoadTerrainPreset(const std::filesystem::path& preset_path,
                                          const std::filesystem::path& data_root,
                                          const WorldgenContentRoots& roots,
                                          const std::stop_token& stop = {});
// Convenience for presets in the standard worlds/atlas/presets layout.
TerrainPresetLoadResult LoadTerrainPreset(const std::filesystem::path& preset_path);

// Explicit CLI preset override, validated against the runtime data root. Failure leaves
// json_text unchanged; successful text is passed to GameSession::CreateWorld.
bool LoadTerrainPresetOverride(const std::filesystem::path& preset_path,
                               const std::filesystem::path& data_root,
                               std::string& json_text,
                               std::string& error);

// Parses an already-parsed preset with the runtime data directory supplied
// explicitly. The disk loader delegates here. Present biome tables and enabled
// structure pools must be readable and valid; absent tables use legacy classification.
// Disabled features require no files. `provenance` only
// labels diagnostics. Identity binds the selected
// biome table, optional cultures and enabled structure files through portable paths.
// The status reader queries links themselves and permits deterministic I/O failure coverage.
// A supplied dependency reader must provide every consumed biome, culture, kit, item, structure and
// species file; bounded hosts can serve validated snapshots without reopening bytes.
TerrainPresetLoadResult LoadTerrainPresetFromJson(
    const nlohmann::json& data,
    const std::filesystem::path& data_root,
    const std::string& provenance = "<memory>",
    const World::WorldgenFileStatusReader& read_status = World::ReadWorldgenSymlinkStatus,
    const World::WorldgenFileReader& dependency_reader = World::ReadWorldgenFile,
    const std::stop_token& stop = {});
// The same, for a game that keeps its content in other folders.
TerrainPresetLoadResult LoadTerrainPresetFromJson(
    const nlohmann::json& data,
    const std::filesystem::path& data_root,
    const WorldgenContentRoots& roots,
    const std::string& provenance = "<memory>",
    const World::WorldgenFileStatusReader& read_status = World::ReadWorldgenSymlinkStatus,
    const World::WorldgenFileReader& dependency_reader = World::ReadWorldgenFile,
    const std::stop_token& stop = {});

} // namespace Luminumbra::world
