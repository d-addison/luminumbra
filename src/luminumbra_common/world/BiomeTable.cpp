#include "BiomeTable.h"
#include "MaterialRegistry.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <type_traits>

#include "nlohmann/json.hpp"

#include "../core/DeterministicRng.h"
#include "../core/FilesystemPath.h"
#include "../core/Log.h"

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

// Climate range edges are quantized onto a fixed 1/1024 grid before hashing so
// the content hash is a stable function of the AUTHORED values (and never of
// float formatting). i32 range is ample for the normalized [-1, 1] domain.
i32 QuantizeClimateEdge(float value) {
    return static_cast<i32>(std::lround(static_cast<double>(value) * 1024.0));
}

// Resolves a material name to its MaterialType id. The mapping mirrors the
// MaterialType enum (Types.h); biomes.json references existing material ids by
// name only (palettes reference material ids; they
// never define new materials).
std::optional<u8> MaterialIdFromName(const std::string& name) {
    if (name == "Air")
        return static_cast<u8>(MaterialType::Air);
    if (name == "Stone")
        return static_cast<u8>(MaterialType::Stone);
    if (name == "Soil")
        return static_cast<u8>(MaterialType::Soil);
    if (name == "Grass")
        return static_cast<u8>(MaterialType::Grass);
    if (name == "Sand")
        return static_cast<u8>(MaterialType::Sand);
    if (name == "Deepslate")
        return static_cast<u8>(MaterialType::Deepslate);
    if (name == "Water")
        return static_cast<u8>(MaterialType::Water);
    // Game-content material names (emissive crystals etc.) are not resolvable
    // here by design: biome palettes name only the generic terrain materials.
    // Unknown names warn and fall back, keeping engine source noun-free.
    return std::nullopt;
}

void WarnUnknownKeys(const nlohmann::json& object,
                     const std::string& scope,
                     std::initializer_list<const char*> known_keys,
                     const std::filesystem::path& table_path,
                     std::vector<std::string>& warnings) {
    if (!object.is_object()) {
        return;
    }
    for (const auto& item : object.items()) {
        bool known = false;
        for (const char* key : known_keys) {
            if (item.key() == key) {
                known = true;
                break;
            }
        }
        if (!known) {
            std::string warning = "biome table '" + Filesystem::GenericUtf8PathString(table_path) +
                                  "' has unknown key " + scope + "." + item.key();
            LUMINUMBRA_CORE_WARN("{}", warning);
            warnings.push_back(std::move(warning));
        }
    }
}

// Only omitted dimensions default to full coverage.
BiomeClimateRange
ParseRange(const nlohmann::json& climate, const char* key, std::vector<std::string>& errors) {
    BiomeClimateRange range;
    if (!climate.is_object() || !climate.contains(key)) {
        return range;
    }
    const nlohmann::json& entry = climate[key];
    if (entry.is_array() && entry.size() == 2 && entry[0].is_number() && entry[1].is_number()) {
        range.min = entry[0].get<float>();
        range.max = entry[1].get<float>();
        if (range.min >= -1.0f && range.max <= 1.0f && range.min < range.max)
            return range;
    }
    errors.push_back(std::string("climate.") + key + " requires an increasing pair in [-1,1]");
    return {};
}

bool HasEnvironment(const BiomeDefinition& row) {
    return row.atmosphere != BiomeAtmosphere{} || !row.ambient_sounds.empty();
}

void ParseEnvironment(const nlohmann::json& env,
                      BiomeDefinition& row,
                      const std::filesystem::path& path,
                      std::vector<std::string>& warnings,
                      std::vector<std::string>& errors) {
    const std::string scope = "biomes[" + std::to_string(row.id) + "].environment";
    if (!env.is_object()) {
        errors.push_back(scope + " requires an object");
        return;
    }
    WarnUnknownKeys(env,
                    scope,
                    {"wetness_bias",
                     "wind_strength",
                     "gust_scale",
                     "weather_weights",
                     "day_tint",
                     "night_tint",
                     "ambient_sounds"},
                    path,
                    warnings);
    const auto number =
        [&](const nlohmann::json& value, const std::string& key, float& target, bool bias = false) {
            const double lower = bias ? -1 : 0;
            const double upper = bias ? 1 : 2;
            if (!value.is_number() || !(value >= lower && value <= upper)) {
                errors.push_back(scope + "." + key + " requires a number in " +
                                 (bias ? "[-1,1]" : "[0,2]"));
                return;
            }
            const auto parsed = value.get<float>();
            target = parsed == 0 ? 0.f : parsed; // Canonicalize signed zero for hashing.
        };
    auto& a = row.atmosphere;
    if (env.contains("wetness_bias"))
        number(env.at("wetness_bias"), "wetness_bias", a.wetness_bias, true);
    if (env.contains("wind_strength"))
        number(env.at("wind_strength"), "wind_strength", a.wind_strength);
    if (env.contains("gust_scale"))
        number(env.at("gust_scale"), "gust_scale", a.gust_scale);
    const auto tint = [&](const char* key, Vec3& rgb) {
        if (!env.contains(key))
            return;
        const auto& channels = env.at(key);
        if (!channels.is_array() || channels.size() != 3) {
            errors.push_back(scope + "." + key + " requires three RGB channels");
            return;
        }
        number(channels.at(0), key, rgb.r);
        number(channels.at(1), key, rgb.g);
        number(channels.at(2), key, rgb.b);
    };
    tint("day_tint", a.day_tint);
    tint("night_tint", a.night_tint);

    if (env.contains("weather_weights")) {
        const auto& weights = env.at("weather_weights");
        if (!weights.is_object()) {
            errors.push_back(scope + ".weather_weights requires an object");
            return;
        }
        constexpr std::array names{"clear", "overcast", "rain", "snow", "fog"};
        for (const auto& [key, value] : weights.items()) {
            const auto it = std::find(names.begin(), names.end(), key);
            if (it == names.end()) {
                errors.push_back(scope + ".weather_weights has unknown category " + key);
                continue;
            }
            number(value,
                   "weather_weights." + key,
                   a.weather_weights[static_cast<std::size_t>(it - names.begin())]);
        }
    }
    if (env.contains("ambient_sounds")) {
        const auto& ids = env.at("ambient_sounds");
        if (!ids.is_array() || ids.size() > 8) {
            errors.push_back(scope + ".ambient_sounds requires an array of at most eight ids");
            return;
        }
        for (const auto& value : ids) {
            const auto id = value.is_string() ? value.get<std::string>() : std::string{};
            if (id.empty() || id.size() > 64 || id.front() < 'a' || id.front() > 'z' ||
                id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") !=
                    std::string::npos ||
                !row.ambient_sounds.insert(id).second) {
                errors.push_back(scope +
                                 ".ambient_sounds requires unique ids [a-z][a-z0-9_]{0,63}");
            }
        }
    }
}

} // namespace

BiomeTable BiomeTable::Load(const std::filesystem::path& table_path,
                            const WorldgenFileReader& read_file) {
    return LoadImpl(table_path, read_file, nullptr);
}

BiomeTable BiomeTable::LoadWithRegistry(const std::filesystem::path& table_path,
                                        const MaterialRegistry& registry,
                                        const WorldgenFileReader& read_file) {
    return LoadImpl(table_path, read_file, &registry);
}

BiomeTable BiomeTable::LoadImpl(const std::filesystem::path& table_path,
                                const WorldgenFileReader& read_file,
                                const MaterialRegistry* registry) {
    BiomeTable table;

    std::string bytes;
    if (!read_file(table_path, bytes)) {
        table.m_errors.push_back("failed to open biome table: " +
                                 Filesystem::GenericUtf8PathString(table_path));
        return table;
    }

    // The JSON lexer treats a raw NUL as end of input, so refuse it before parsing.
    if (bytes.find('\0') != std::string::npos) {
        table.m_errors.push_back("failed to parse biome table JSON '" +
                                 Filesystem::GenericUtf8PathString(table_path) +
                                 "': raw NUL in content");
        return table;
    }

    nlohmann::json data;
    try {
        data = nlohmann::json::parse(bytes);
    } catch (const nlohmann::json::exception& e) {
        table.m_errors.push_back("failed to parse biome table JSON '" +
                                 Filesystem::GenericUtf8PathString(table_path) + "': " + e.what());
        return table;
    }

    if (!data.is_object() || !data.contains("biomes") || !data["biomes"].is_array()) {
        table.m_errors.push_back("biome table is missing array 'biomes': " +
                                 Filesystem::GenericUtf8PathString(table_path));
        return table;
    }

    WarnUnknownKeys(data,
                    "$",
                    {"schema", "description", "blend_width_m", "biomes"},
                    table_path,
                    table.m_warnings);
    if (data.contains("blend_width_m")) {
        const auto& width = data.at("blend_width_m");
        if (!width.is_number() || width < 0 || !std::isfinite(width.get<float>())) {
            table.m_errors.emplace_back("blend_width_m requires a finite nonnegative number");
            return table;
        }
        table.m_blend_width_m = width.get<float>();
    }

    std::array<bool, 256> id_seen{};
    for (const auto& entry : data["biomes"]) {
        if (!entry.is_object()) {
            table.m_errors.push_back("biome table entry is not an object");
            continue;
        }
        if (!entry.contains("id") || !entry["id"].is_number_integer()) {
            table.m_errors.push_back("biome table entry is missing an integer id");
            continue;
        }
        const int64_t raw_id = entry["id"].get<int64_t>();
        if (raw_id < 0 || raw_id >= static_cast<int64_t>(kNoBiome)) {
            table.m_errors.push_back("biome id out of range [0, 254]: " + std::to_string(raw_id));
            continue;
        }
        const u8 id = static_cast<u8>(raw_id);
        if (id_seen[id]) {
            table.m_errors.push_back("duplicate biome id: " + std::to_string(raw_id));
            continue;
        }
        id_seen[id] = true;

        BiomeDefinition biome;
        biome.id = id;
        biome.name = entry.value("name", std::string{});

        const nlohmann::json climate =
            entry.contains("climate") ? entry["climate"] : nlohmann::json::object();
        if (!climate.is_object())
            table.m_errors.push_back("biome climate must be an object");
        biome.continentalness = ParseRange(climate, "continentalness", table.m_errors);
        biome.erosion = ParseRange(climate, "erosion", table.m_errors);
        biome.peaks_valleys = ParseRange(climate, "peaks_valleys", table.m_errors);
        biome.temperature = ParseRange(climate, "temperature", table.m_errors);
        biome.humidity = ParseRange(climate, "humidity", table.m_errors);
        WarnUnknownKeys(climate,
                        "biomes[" + std::to_string(raw_id) + "].climate",
                        {"continentalness", "erosion", "peaks_valleys", "temperature", "humidity"},
                        table_path,
                        table.m_warnings);

        if (entry.contains("surface") && entry["surface"].is_object()) {
            const nlohmann::json& surface = entry["surface"];
            const auto assign = [&](const char* key, u8& slot) {
                if (surface.contains(key) && surface[key].is_string()) {
                    const std::string material_name = surface[key].get<std::string>();
                    const std::optional<u8> material_id = registry != nullptr
                                                              ? registry->Resolve(material_name)
                                                              : MaterialIdFromName(material_name);
                    if (material_id.has_value()) {
                        slot = *material_id;
                    } else {
                        table.m_errors.push_back("biome '" + biome.name + "' surface." + key +
                                                 " references unknown material '" + material_name +
                                                 "'");
                    }
                }
            };
            assign("top", biome.palette.top);
            assign("filler", biome.palette.filler);
            assign("depth", biome.palette.depth);
            assign("underwater", biome.palette.underwater);
            WarnUnknownKeys(surface,
                            "biomes[" + std::to_string(raw_id) + "].surface",
                            {"top", "filler", "depth", "underwater"},
                            table_path,
                            table.m_warnings);
        } else {
            table.m_errors.push_back("biome '" + biome.name +
                                     "' is missing a surface palette object");
        }

        //  vegetation is now CONSUMED render-side (foliage scatter
        // density). Render-only: NOT mixed into compute_content_hash (see the
        // note there) so it never invalidates far-LOD tiles or perturbs
        // world_hash. The scatter labels stay opaque game content.
        if (entry.contains("vegetation") && entry["vegetation"].is_object()) {
            const nlohmann::json& veg = entry["vegetation"];
            if (veg.contains("density")) {
                const auto& density = veg["density"];
                if (!density.is_number() || !(density >= 0 && density <= 1))
                    table.m_errors.push_back("vegetation.density requires a number in [0,1]");
                else
                    biome.vegetation.density = density.get<float>();
            }
            if (veg.contains("scatter") && veg["scatter"].is_array()) {
                for (const auto& s : veg["scatter"]) {
                    if (s.is_string()) {
                        biome.vegetation.scatter.push_back(s.get<std::string>());
                    }
                }
            }
            WarnUnknownKeys(veg,
                            "biomes[" + std::to_string(raw_id) + "].vegetation",
                            {"density", "scatter"},
                            table_path,
                            table.m_warnings);
        }
        // reverb is now CONSUMED (per-biome environmental audio).
        if (entry.contains("reverb") && entry["reverb"].is_object()) {
            const nlohmann::json& reverb = entry["reverb"];
            biome.reverb.preset = reverb.value("preset", biome.reverb.preset);
            biome.reverb.wet = std::clamp(reverb.value("wet", biome.reverb.wet), 0.0f, 1.0f);
            biome.reverb.dry = std::clamp(reverb.value("dry", biome.reverb.dry), 0.0f, 1.0f);
            biome.reverb.decay = std::max(0.0f, reverb.value("decay", biome.reverb.decay));
            if (reverb.contains("override")) {
                if (reverb["override"].is_boolean()) {
                    biome.reverb.override_estimate = reverb["override"].get<bool>();
                } else {
                    table.m_errors.push_back("reverb.override requires a boolean");
                }
            }
            WarnUnknownKeys(reverb,
                            "biomes[" + std::to_string(raw_id) + "].reverb",
                            {"preset", "wet", "dry", "decay", "override"},
                            table_path,
                            table.m_warnings);
        }

        if (entry.contains("environment")) {
            ParseEnvironment(
                entry.at("environment"), biome, table_path, table.m_warnings, table.m_errors);
        }
        WarnUnknownKeys(entry,
                        "biomes[" + std::to_string(raw_id) + "]",
                        {"id",
                         "name",
                         "description",
                         "climate",
                         "surface",
                         "vegetation",
                         "reverb",
                         "environment"},
                        table_path,
                        table.m_warnings);

        table.m_biomes.push_back(std::move(biome));
    }

    if (!table.m_errors.empty()) {
        // Structural errors leave the table empty so the caller falls back to
        // legacy single-material behavior rather than mis-classifying terrain.
        table.m_biomes.clear();
        return table;
    }

    table.rebuild_index();
    table.m_has_environment =
        std::any_of(table.m_biomes.begin(), table.m_biomes.end(), HasEnvironment);
    table.m_content_hash = table.compute_content_hash();
    table.m_ok = true;
    return table;
}

void BiomeTable::rebuild_index() {
    m_id_to_index.fill(kNoBiome);
    for (std::size_t i = 0; i < m_biomes.size(); ++i) {
        m_id_to_index[m_biomes[i].id] = static_cast<u8>(i);
    }
}

u8 BiomeTable::lookup(float continentalness,
                      float erosion,
                      float peaks_valleys,
                      float temperature,
                      float humidity) const {
    for (const BiomeDefinition& biome : m_biomes) {
        if (biome.continentalness.contains(continentalness) && biome.erosion.contains(erosion) &&
            biome.peaks_valleys.contains(peaks_valleys) &&
            biome.temperature.contains(temperature) && biome.humidity.contains(humidity)) {
            return biome.id;
        }
    }
    return kNoBiome;
}

BiomeBlend BiomeTable::blend(const BiomeClimateSample& climate) const {
    const auto resolve = [this](const BiomeClimate& c) {
        return lookup(c[0], c[1], c[2], c[3], c[4]);
    };
    const auto& values = climate.values;
    const u8 primary = resolve(values);
    BiomeBlend result{primary, kNoBiome, 0, vegetation_for(primary).density};
    if (primary == kNoBiome || m_blend_width_m == 0) {
        return result;
    }

    // In climate space the winner can change by entering an earlier rectangle
    // or leaving its own. Project onto each such face and use first-match again
    // just across it, so a hidden row cannot leak through an overlapping one.
    const float radius = m_blend_width_m * 0.5f;
    float nearest = radius;
    const auto consider = [&](float distance, const BiomeClimate& across) {
        if (distance < nearest) {
            const u8 other = resolve(across);
            if (other != primary && other != kNoBiome) {
                nearest = distance;
                result.neighbor = other;
            }
        }
    };
    for (const auto& row : m_biomes) {
        const std::array ranges{
            row.continentalness, row.erosion, row.peaks_valleys, row.temperature, row.humidity};
        if (row.id == primary) {
            for (std::size_t i = 0; i < ranges.size(); ++i) {
                const float rate = climate.rates[i];
                if (!(rate > 0)) {
                    continue;
                }
                auto across = values;
                if (ranges[i].min > -1) {
                    across[i] = std::nextafter(ranges[i].min, -1.0f);
                    consider((values[i] - ranges[i].min) / rate, across);
                }
                if (ranges[i].max < 1) {
                    across[i] = ranges[i].max;
                    consider((ranges[i].max - values[i]) / rate, across);
                }
            }
            break;
        }

        // For a corner all violated dimensions must reach their ranges.
        auto across = values;
        float distance = 0;
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            const auto& range = ranges[i];
            if (range.contains(values[i])) {
                continue;
            }
            if (!(climate.rates[i] > 0)) {
                distance = radius;
                break;
            }
            const float edge = std::clamp(values[i], range.min, range.max);
            across[i] = edge == range.min ? edge : std::nextafter(edge, range.min);
            distance = std::max(distance, std::abs(values[i] - edge) / climate.rates[i]);
        }
        consider(distance, across);
    }
    if (result.neighbor != kNoBiome) {
        result.neighbor_weight = 0.5f * (1 - nearest / radius);
        result.density = std::lerp(
            result.density, vegetation_for(result.neighbor).density, result.neighbor_weight);
    }
    return result;
}

const BiomeDefinition* BiomeTable::definition(u8 id) const {
    const auto index = m_id_to_index[id];
    return index < m_biomes.size() ? &m_biomes[index] : nullptr;
}

BiomeAtmosphere BiomeTable::atmosphere(const BiomeBlend& sample) const {
    const auto* primary = definition(sample.primary);
    if (!primary)
        return {};
    auto result = primary->atmosphere;
    const auto* neighbor = definition(sample.neighbor);
    const float t = sample.neighbor_weight;
    if (!neighbor || t == 0)
        return result;
    const auto& other = neighbor->atmosphere;
    result.wetness_bias = std::lerp(result.wetness_bias, other.wetness_bias, t);
    result.wind_strength = std::lerp(result.wind_strength, other.wind_strength, t);
    result.gust_scale = std::lerp(result.gust_scale, other.gust_scale, t);
    for (std::size_t i = 0; i < result.weather_weights.size(); ++i) {
        auto& weight = result.weather_weights[i];
        weight = std::lerp(weight, other.weather_weights[i], t);
    }
    result.day_tint = glm::mix(result.day_tint, other.day_tint, t);
    result.night_tint = glm::mix(result.night_tint, other.night_tint, t);
    return result;
}

std::map<std::string, float> BiomeTable::ambient_mix(const BiomeBlend& sample) const {
    std::map<std::string, float> gains;
    const auto add = [&](u8 id, float weight) {
        const auto* row = definition(id);
        if (row && weight > 0) {
            for (const auto& sound : row->ambient_sounds)
                gains[sound] += weight;
        }
    };
    add(sample.primary, 1 - sample.neighbor_weight);
    add(sample.neighbor, sample.neighbor_weight);
    return gains;
}

u8 BiomeTable::surface_biome(const BiomeBlend& sample, int seed, float x, float z) const {
    if (sample.neighbor_weight == 0) {
        return sample.primary;
    }
    // One draw per signed metre column, shared by every depth and mesh path.
    const auto column = [](float coordinate) {
        return std::bit_cast<u32>(std::floor(coordinate) + 0.0f);
    };
    auto rng = luminumbra::core::DeterministicRng::seeded(
        static_cast<u32>(seed) ^ 0x5355524641434501ull, column(x), column(z));
    return sample.choose(rng.next_unit());
}

const BiomeSurfacePalette& BiomeTable::palette_for(u8 biome_id) const {
    if (biome_id < m_id_to_index.size()) {
        const u8 index = m_id_to_index[biome_id];
        if (index != kNoBiome && index < m_biomes.size()) {
            return m_biomes[index].palette;
        }
    }
    return m_default_palette;
}

const BiomeReverb& BiomeTable::reverb_for(u8 biome_id) const {
    if (biome_id < m_id_to_index.size()) {
        const u8 index = m_id_to_index[biome_id];
        if (index != kNoBiome && index < m_biomes.size()) {
            return m_biomes[index].reverb;
        }
    }
    return m_default_reverb;
}

const BiomeVegetation& BiomeTable::vegetation_for(u8 biome_id) const {
    if (biome_id < m_id_to_index.size()) {
        const u8 index = m_id_to_index[biome_id];
        if (index != kNoBiome && index < m_biomes.size()) {
            return m_biomes[index].vegetation;
        }
    }
    return m_default_vegetation;
}

const std::string& BiomeTable::name_for(u8 biome_id) const {
    static const std::string kNoneName = "none";
    if (biome_id < m_id_to_index.size()) {
        const u8 index = m_id_to_index[biome_id];
        if (index != kNoBiome && index < m_biomes.size()) {
            return m_biomes[index].name;
        }
    }
    return kNoneName;
}

// NOTE: reverb AND vegetation are deliberately NOT mixed into
// compute_content_hash. The
// content hash gates the terrain far-LOD cache (ComputeTerrainParamsHash), and
// reverb is audio-only - a reverb retune must not invalidate terrain tiles.
u64 BiomeTable::compute_content_hash() const {
    u64 hash = kFnvOffsetBasis;
    const auto mix_range = [&hash](const BiomeClimateRange& range) {
        const i32 lo = QuantizeClimateEdge(range.min);
        const i32 hi = QuantizeClimateEdge(range.max);
        FnvMixValue(hash, lo);
        FnvMixValue(hash, hi);
    };
    for (const BiomeDefinition& biome : m_biomes) {
        FnvMixValue(hash, biome.id);
        mix_range(biome.continentalness);
        mix_range(biome.erosion);
        mix_range(biome.peaks_valleys);
        mix_range(biome.temperature);
        mix_range(biome.humidity);
        FnvMixValue(hash, biome.palette.top);
        FnvMixValue(hash, biome.palette.filler);
        FnvMixValue(hash, biome.palette.depth);
        FnvMixValue(hash, biome.palette.underwater);
        // Preserve the legacy byte stream for tables with neutral environments.
        if (m_has_environment) {
            const auto& a = biome.atmosphere;
            FnvMixValue(hash, a.wetness_bias);
            FnvMixValue(hash, a.wind_strength);
            FnvMixValue(hash, a.gust_scale);
            for (const float weight : a.weather_weights)
                FnvMixValue(hash, weight);
            for (const auto& tint : {a.day_tint, a.night_tint}) {
                FnvMixValue(hash, tint.r);
                FnvMixValue(hash, tint.g);
                FnvMixValue(hash, tint.b);
            }
            FnvMixValue(hash, static_cast<u8>(biome.ambient_sounds.size()));
            for (const auto& id : biome.ambient_sounds) {
                FnvMixValue(hash, static_cast<u8>(id.size()));
                FnvMix(hash, id.data(), id.size());
            }
        }
        // Preserve historical bytes without bindings. Include the resolved selection
        // per row so renaming or swapping rows also invalidates cached terrain.
        if (has_cultures()) {
            const auto mix_name = [&](const std::string& name) {
                FnvMixValue(hash, static_cast<u64>(name.size()));
                FnvMix(hash, name.data(), name.size());
            };
            const auto* kit = culture_for(biome.id);
            FnvMixValue(hash, static_cast<u8>(kit != nullptr));
            if (kit) {
                mix_name(kit->key);
                FnvMixValue(hash, static_cast<u64>(kit->structures.size()));
                for (const auto& [type, pieces] : kit->structures) {
                    mix_name(type);
                    FnvMixValue(hash, static_cast<u64>(pieces.size()));
                    for (const auto& piece : pieces) {
                        mix_name(piece);
                    }
                }
            }
        }
    }
    // Preserve the historical stream for omitted and explicit zero widths.
    if (m_blend_width_m > 0) {
        FnvMixValue(hash, m_blend_width_m);
    }
    return hash;
}

} // namespace Luminumbra::World
