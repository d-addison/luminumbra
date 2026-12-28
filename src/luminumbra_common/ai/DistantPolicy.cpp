#include "DistantPolicy.h"

#include "DistantContentLimits.h"
#include "LifeStage.h"
#include "core/CaptureContentPaths.h"
#include "core/JsonCompare.h"
#include "foliage/SpeciesId.h"
#include "persistence/SavedInputLimits.h"
#include "persistence/WorldPersistenceRoundtrip.h"
#include "world/TerrainPresetLoader.h"
#include "world/WorldgenDependencySnapshot.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace luminumbra::ai {
namespace {
namespace fs = std::filesystem;
namespace World = Luminumbra::World;
namespace Persistence = Luminumbra::Persistence;
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;
using Snapshot = World::WorldgenDependencySnapshot;
constexpr std::string_view kTag = ":distant-v1:";
constexpr std::size_t kDigest = 16;
constexpr std::size_t kMaxInventoryBytes = 16 * DistantPolicy::kMaxDocumentBytes;

void Require(bool valid, const char* reason) {
    if (!valid)
        throw std::invalid_argument(reason);
}

Json StrictDocument(std::string_view bytes) {
    Require(bytes.size() <= DistantPolicy::kMaxDocumentBytes &&
                bytes.find('\0') == std::string_view::npos &&
                Persistence::SavedInputLimits::JsonDepthAllowed(bytes),
            "Invalid simulation document bytes or depth");
    std::vector<std::set<std::string>> keys;
    return Json::parse(bytes, [&](int, Json::parse_event_t event, Json& value) {
        using Event = Json::parse_event_t;
        if (event == Event::object_start)
            keys.emplace_back();
        else if (event == Event::object_end)
            keys.pop_back();
        else if (event == Event::key || (event == Event::value && value.is_string())) {
            const auto& text = value.get_ref<const std::string&>();
            Require(text.find('\0') == std::string::npos, "NUL in simulation content");
            if (event == Event::key)
                Require(keys.back().insert(text).second, "Duplicate simulation content key");
        }
        return true;
    });
}

void Keys(const Json& value, std::initializer_list<std::string_view> allowed) {
    Require(value.is_object(), "Expected a simulation content object");
    for (const auto& item : value.items())
        Require(std::find(allowed.begin(), allowed.end(), item.key()) != allowed.end(),
                "Unknown simulation content key");
}

double Number(const Json& value, double lower, double upper) {
    Require(value.is_number(), "Expected a numeric species value");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && number >= lower && number <= upper,
            "Species value out of range");
    return number;
}

// The general registry also serves legacy presentation callers. Validate before
// passing the same bytes to its permissive parser so no defaults mask bad data.
void ValidateSpecies(const Json& value) {
    Keys(value,
         {"schema",
          "id",
          "display_name",
          "predator",
          "nocturnal",
          "rarity",
          "health",
          "base_color",
          "biomes",
          "brain",
          "genome_ranges",
          "growth",
          "flight",
          "attack"});
    Require(!value.contains("schema") || value.at("schema") == "luminumbra.creature.species.v1",
            "Unknown creature species schema");
    const auto name = [](const Json& text) {
        Require(text.is_string() && !text.get_ref<const std::string&>().empty() &&
                    text.get_ref<const std::string&>().size() <= kMaxCreatureString,
                "Invalid species name");
    };
    name(value.at("id"));
    if (value.contains("display_name"))
        name(value.at("display_name"));
    for (const auto* key : {"predator", "nocturnal"})
        Require(!value.contains(key) || value.at(key).is_boolean(), "Invalid species flag");
    if (value.contains("rarity"))
        Number(value.at("rarity"), 0, 1);
    if (value.contains("health"))
        Number(value.at("health"), 1, kMaxCreatureHealthPoints);
    if (value.contains("base_color")) {
        const auto& color = value.at("base_color");
        Require(color.is_array() && color.size() == 3, "Invalid species color");
        for (const auto& channel : color)
            Number(channel, 0, 1);
    }
    if (value.contains("biomes")) {
        const auto& biomes = value.at("biomes");
        Require(biomes.is_array() && biomes.size() <= kMaxCreatureVector, "Invalid species biomes");
        std::set<std::string> seen;
        for (const auto& biome : biomes) {
            name(biome);
            Require(seen.insert(biome.get<std::string>()).second, "Duplicate species biome");
        }
    }
    constexpr double limit = std::numeric_limits<float>::max();
    if (value.contains("brain")) {
        const auto& brain = value.at("brain");
        Keys(brain,
             {"wander_weight",
              "rest_weight",
              "sleep_weight",
              "hunt_weight",
              "flee_weight",
              "graze_weight",
              "flee_logistic_m",
              "flee_logistic_c"});
        for (const auto& weight : brain)
            Number(weight, -limit, limit);
    }
    if (value.contains("growth")) {
        GrowthProfile profile;
        Require(ParseGrowth(value.at("growth"), profile), "Invalid creature growth");
    }
    if (value.contains("flight")) {
        // Names and finiteness only: CreatureSpeciesRegistry owns the exact ranges and
        // cross-checks.
        const auto& flight = value.at("flight");
        Keys(flight,
             {"cruise_speed_mps",  "flee_speed_mps",     "climb_rate_mps",     "descent_rate_mps",
              "turn_rate_deg_s",   "max_bank_deg",       "max_pitch_deg",      "cruise_agl_m",
              "min_clearance_m",   "max_agl_m",          "lookahead_s",        "circle_radius_m",
              "flight_seconds",    "recover_seconds",    "min_takeoff_energy", "min_flee_energy",
              "land_energy",       "max_landing_slope",  "water_margin_m",     "landing_search_m",
              "max_precipitation", "ground_urge_seconds"});
        for (const auto& item : flight)
            Number(item, 0, 3600);
    }
    if (value.contains("attack")) {
        // The species registry checks the names and the range of each field.
        const auto& attack = value.at("attack");
        Require(attack.is_object(), "Invalid creature attack");
        for (const auto& item : attack)
            if (!item.is_string())
                Number(item, 0, 1'000'000);
    }
    if (value.contains("genome_ranges")) {
        const auto& genes = value.at("genome_ranges");
        Keys(genes,
             {"move_speed",
              "vigilance",
              "hunger_threshold",
              "size_scale",
              "vision_cos_half_fov",
              "vision_range",
              "hearing_range"});
        for (const auto& range : genes) {
            Require(range.is_array() && range.size() == 2, "Invalid species gene range");
            Require(Number(range[0], -limit, limit) <= Number(range[1], -limit, limit),
                    "Inverted species gene range");
        }
    }
}

std::uint32_t Integer(const Json& value, std::uint32_t maximum, std::uint32_t minimum = 0) {
    Require(value.is_number_unsigned(), "Expected unsigned distant policy integer");
    const auto number = value.get<std::uint64_t>();
    Require(number >= minimum && number <= maximum, "Distant policy integer out of range");
    return static_cast<std::uint32_t>(number);
}

DistantCreatureRules Rules(const Json& row) {
    Keys(row,
         {"coarse_need_rate_ppm",
          "coarse_travel_m_per_cadence",
          "promote_distance_m",
          "lifespan_cadences",
          "reproduce_cadences"});
    constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
    return {Integer(row.at("coarse_need_rate_ppm"), 1000000),
            Integer(row.at("coarse_travel_m_per_cadence"), 512),
            static_cast<std::uint16_t>(Integer(row.at("promote_distance_m"), 65535)),
            Integer(row.at("lifespan_cadences"), maximum),
            Integer(row.at("reproduce_cadences"), maximum)};
}
} // namespace

const DistantCreatureRules* DistantPolicy::Find(std::uint16_t species) const {
    const auto entry = m_entries.find(species);
    return entry == m_entries.end() ? nullptr : &entry->second.rules;
}

const DistantPlantRules* DistantPolicy::FindPlant(std::uint16_t species) const {
    const auto entry = m_plants.find(species);
    return entry == m_plants.end() ? nullptr : &entry->second.second;
}

bool DistantPolicy::TryAdd(DistantPopulation& counts,
                           std::uint16_t species,
                           std::int32_t x,
                           std::int32_t z) const {
    const auto key = std::pair{x, z};
    if (!Find(species) || counts.total >= m_limits.max_creatures ||
        (counts.species.contains(species) &&
         counts.species.at(species) >= m_limits.max_per_species) ||
        (counts.regions.contains(key) && counts.regions.at(key) >= m_limits.max_per_region))
        return false;
    ++counts.total;
    ++counts.species[species];
    ++counts.regions[key];
    return true;
}

bool DistantPolicy::RoomToBreed(const DistantPopulation& counts,
                                const RegionHerds& herds,
                                std::uint16_t species,
                                std::int32_t x,
                                std::int32_t z) const {
    if (!m_founders)
        return true;
    const auto founded =
        static_cast<std::size_t>(std::count(m_founders->begin(), m_founders->end(), species));
    if (founded == 0)
        return true;
    const auto living = [](const auto& map, const auto& key) {
        const auto found = map.find(key);
        return found == map.end() ? std::size_t{0} : found->second;
    };
    if (living(herds, std::tuple{x, z, species}) > founded)
        return false;
    const bool rare = living(counts.species, species) < 2 * founded;
    return rare || living(counts.regions, std::pair{x, z}) <
                       std::max<std::size_t>(m_founders->size() / 3, 2);
}

SquareKey DistantPolicy::SquareAt(std::int64_t x_mm, std::int64_t z_mm) {
    const auto square = [](std::int64_t mm) {
        const auto quotient = mm / WildlifeBounds::kSquareMm;
        return quotient - (mm % WildlifeBounds::kSquareMm < 0 ? 1 : 0);
    };
    return {square(x_mm), square(z_mm)};
}

bool DistantPolicy::SquareOpen(const DistantPopulation& counts,
                               SquareKey square,
                               bool predator) const {
    if (!m_bounds)
        return true;
    const auto found = counts.squares.find(square);
    const auto load = found == counts.squares.end() ? SquareLoad{} : found->second;
    return load.animals < m_bounds->animals_per_square &&
           (!predator || load.predators < m_bounds->predators_per_square);
}

void DistantPolicy::Arrive(DistantPopulation& counts, SquareKey square, bool predator) const {
    if (!m_bounds)
        return;
    auto& load = counts.squares[square];
    ++load.animals;
    load.predators += predator ? 1 : 0;
}

void DistantPolicy::Leave(DistantPopulation& counts, SquareKey square, bool predator) const {
    if (!m_bounds)
        return;
    auto& load = counts.squares.at(square);
    --load.animals;
    load.predators -= predator ? 1 : 0;
}

bool DistantPolicy::TryAddAnimal(DistantPopulation& counts,
                                 std::uint16_t species,
                                 std::int32_t x,
                                 std::int32_t z,
                                 SquareKey square,
                                 bool predator,
                                 bool living) const {
    if (living && !SquareOpen(counts, square, predator))
        return false;
    if (!TryAdd(counts, species, x, z))
        return false;
    if (living)
        Arrive(counts, square, predator);
    return true;
}

bool DistantPolicy::TryAddExisting(DistantPopulation& counts,
                                   std::uint16_t species,
                                   std::int32_t x,
                                   std::int32_t z,
                                   SquareKey square,
                                   bool predator,
                                   bool living) const {
    if (!TryAdd(counts, species, x, z))
        return false;
    if (living)
        Arrive(counts, square, predator);
    return true;
}

Json DistantPolicy::Document() const {
    Json rows = Json::object();
    for (const auto& [id, entry] : m_entries) {
        (void)id;
        const auto& rules = entry.rules;
        rows[entry.name] = {{"coarse_need_rate_ppm", rules.coarse_need_rate_ppm},
                            {"coarse_travel_m_per_cadence", rules.coarse_travel_m_per_cadence},
                            {"promote_distance_m", rules.promote_distance_m},
                            {"lifespan_cadences", rules.lifespan_cadences},
                            {"reproduce_cadences", rules.reproduce_cadences}};
    }
    Json document{{"schema", kSchema},
                  {"creature_species", std::move(rows)},
                  {"population",
                   {{"max_creatures", m_limits.max_creatures},
                    {"max_per_species", m_limits.max_per_species},
                    {"max_per_region", m_limits.max_per_region}}}};
    if (m_founders) {
        auto& founders = document["population"]["founders"];
        founders = Json::array();
        for (const auto species : *m_founders)
            founders.push_back(m_entries.at(species).name);
    }
    if (m_bounds) {
        auto& bounds = document["population"]["bounds"];
        bounds = {{"player_distance_m", m_bounds->player_distance_m},
                  {"predator_distance_m", m_bounds->predator_distance_m},
                  {"animals_per_square", m_bounds->animals_per_square},
                  {"predators_per_square", m_bounds->predators_per_square},
                  {"active_near_player", m_bounds->active_near_player},
                  {"generalists", Json::array()}};
        for (const auto species : m_bounds->generalists)
            bounds["generalists"].push_back(m_entries.at(species).name);
    }
    // Preserve the canonical bytes of policies without plant overrides.
    for (const auto& [id, entry] : m_plants) {
        (void)id;
        const auto& [name, rules] = entry;
        document["plant_species"][name] = {{"max_cadence_shift", rules.max_cadence_shift},
                                           {"resume_cap_ticks", rules.resume_cap_ticks}};
    }
    return document;
}

std::string DistantPolicy::CanonicalBytes() const {
    return Document().dump();
}

DistantPolicy DistantPolicy::Resolve(const Json* document,
                                     const Snapshot& inventory,
                                     const std::string& species_root) {
    DistantPolicy candidate;
    const auto species = SpeciesIndex(inventory);
    if (!document)
        for (const auto& [name, id] : species)
            candidate.m_entries.emplace(id, Entry{name, {}});
    candidate.m_limits = {kMaxCreatures, kMaxCreatures, kMaxCreatures};
    if (document) {
        Keys(*document, {"schema", "creature_species", "population", "plant_species"});
        Require(JsonEquals(document->at("schema"), kSchema), "Unknown distant policy schema");
        const auto& rows = document->at("creature_species");
        Require(rows.is_object() && rows.size() <= kMaxSpecies, "Invalid creature policy table");
        for (const auto& item : rows.items()) {
            const auto found = species.find(item.key());
            Require(found != species.end(), "Unknown distant creature species");
            candidate.m_entries.emplace(found->second, Entry{item.key(), Rules(item.value())});
        }
        if (document->contains("plant_species")) {
            const auto& plants = document->at("plant_species");
            Require(plants.is_object() && plants.size() <= kMaxSpecies,
                    "Invalid plant policy table");
            for (const auto& [name, row] : plants.items()) {
                Require(!name.empty() && name.size() <= kMaxCreatureString, "Invalid plant name");
                Keys(row, {"max_cadence_shift", "resume_cap_ticks"});
                const DistantPlantRules rules{
                    static_cast<std::uint8_t>(Integer(row.at("max_cadence_shift"), 8, 1)),
                    Integer(row.at("resume_cap_ticks"), 36000)};
                Require(
                    candidate.m_plants.try_emplace(foliage::SpeciesId16(name), name, rules).second,
                    "Colliding plant policy IDs");
            }
        }
        const auto& limits = document->at("population");
        Keys(limits, {"max_creatures", "max_per_species", "max_per_region", "founders", "bounds"});
        const auto total = Integer(limits.at("max_creatures"), kMaxCreatures, 1);
        candidate.m_limits = {total,
                              Integer(limits.at("max_per_species"), total, 1),
                              Integer(limits.at("max_per_region"), total, 1)};
        if (limits.contains("founders")) {
            const auto& names = limits.at("founders");
            Require(names.is_array() && names.size() <= kMaxFounders,
                    "Invalid regional founder list");
            auto& founders = candidate.m_founders.emplace();
            DistantPopulation empty_region;
            for (const auto& name : names) {
                const auto found = species.find(name.get<std::string>());
                Require(found != species.end() &&
                            candidate.TryAdd(empty_region, found->second, 0, 0),
                        "Unknown, excluded or over-limit regional founder");
                founders.push_back(found->second);
            }
        }
        if (limits.contains("bounds")) {
            const auto& row = limits.at("bounds");
            Keys(row,
                 {"player_distance_m",
                  "predator_distance_m",
                  "animals_per_square",
                  "predators_per_square",
                  "active_near_player",
                  "generalists"});
            const auto animals = Integer(row.at("animals_per_square"), total, 1);
            auto& bounds = candidate.m_bounds.emplace(
                WildlifeBounds{Integer(row.at("player_distance_m"), 256),
                               Integer(row.at("predator_distance_m"), 256),
                               animals,
                               Integer(row.at("predators_per_square"), animals),
                               Integer(row.at("active_near_player"), total, 1),
                               {}});
            const auto& names = row.at("generalists");
            Require(names.is_array() && names.size() <= kMaxSpecies, "Invalid generalist list");
            for (const auto& name : names) {
                const auto found = species.find(name.get<std::string>());
                Require(found != species.end() && candidate.Find(found->second) &&
                            bounds.generalists.insert(found->second).second,
                        "Unknown, excluded or repeated generalist");
            }
        }
        candidate.m_authored = true;
    }
    Json manifest = Json::array();
    for (const auto& row : inventory.manifest)
        if (!row.empty() && !species_root.empty() &&
            (row.front() == species_root || row.front().starts_with(species_root + "/")))
            manifest.push_back(row);
    auto canonical = candidate.Document();
    const auto population = canonical.at("population").dump();
    canonical.erase("population");
    candidate.m_identity = Persistence::StableChecksum(canonical.dump()) +
                           Persistence::StableChecksum("creature-species:v1:" + manifest.dump()) +
                           Persistence::StableChecksum("creature-population:v1:" + population);
    return candidate;
}

bool DistantPolicy::Parse(std::string_view bytes,
                          const Snapshot& inventory,
                          DistantPolicy& out,
                          std::string& error) {
    try {
        const auto document = StrictDocument(bytes);
        out = Resolve(&document, inventory);
        error.clear();
        return true;
    } catch (const std::exception& failure) {
        error = std::string("Invalid distant policy: ") + failure.what();
        return false;
    }
}

Luminumbra::world::TerrainPresetLoadResult
DistantPolicy::LoadSessionPreset(const nlohmann::json& source,
                                 const std::filesystem::path& data_root,
                                 bool active_regions,
                                 std::shared_ptr<const DistantPolicy>& policy,
                                 const std::stop_token& stop) {
    return LoadSessionPreset(source, data_root, active_regions, policy, stop, {});
}

Luminumbra::world::TerrainPresetLoadResult
DistantPolicy::LoadSessionPreset(const nlohmann::json& source,
                                 const std::filesystem::path& data_root,
                                 bool active_regions,
                                 std::shared_ptr<const DistantPolicy>& policy,
                                 const std::stop_token& stop,
                                 const Luminumbra::world::WorldgenContentRoots& roots) {
    using namespace Luminumbra;
    // The loader reports normalized folders. A trailing separator names the same one.
    auto species_folder = Filesystem::LexicallyNormalPath(Filesystem::PathFromUtf8(roots.species));
    if (!species_folder.empty() && !species_folder.has_filename())
        species_folder = species_folder.parent_path();
    const auto species_root = Filesystem::GenericUtf8PathString(species_folder);
    const auto species_dir = data_root / species_folder;
    if (!active_regions) {
        policy.reset();
        // Syntax errors can hide a mandatory behaviour before the species parser
        // even sees its key. Reject ambiguous files when opening a session. The
        // standalone preset inspector can still report skipped definitions.
        const auto read = [&](const fs::path& path, std::string& bytes) {
            return World::ReadWorldgenFile(path, bytes) &&
                   (path.parent_path() != species_dir || Json::accept(bytes));
        };
        return world::LoadTerrainPresetFromJson(
            source, data_root, roots, "<memory>", World::ReadWorldgenSymlinkStatus, read, stop);
    }

    const auto common = data_root / "common";
    const auto& inputs = Filesystem::capture_content_paths();
    std::size_t remaining = kMaxInventoryBytes;
    std::size_t count = 0;
    const auto read = [&](const fs::path& path, std::string& bytes) {
        if (path.parent_path() != species_dir)
            return World::ReadWorldgenFile(path, bytes);
        if (++count > kMaxSpecies ||
            !inputs.read_file(path, bytes, std::min(remaining, kMaxDocumentBytes)))
            return false;
        remaining -= bytes.size();
        ValidateSpecies(StrictDocument(bytes));
        return true;
    };
    auto preset = world::LoadTerrainPresetFromJson(
        source, data_root, roots, "<memory>", World::ReadWorldgenSymlinkStatus, read, stop);
    if (!preset.ok)
        return preset;
    try {
        const auto& inventory = *preset.params.worldgen_dependencies;
        const auto path = common / "sim/distant_policy.json";
        auto candidate = std::make_shared<DistantPolicy>();
        const auto parent = fs::symlink_status(path.parent_path());
        Require(!fs::exists(parent) || fs::is_directory(parent), "Invalid simulation directory");
        const auto status = fs::symlink_status(path);
        if (fs::exists(status)) {
            Require(fs::is_regular_file(status), "Invalid distant policy file");
            std::string bytes;
            Require(inputs.read_file(path, bytes, kMaxDocumentBytes), "Unreadable distant policy");
            const auto document = StrictDocument(bytes);
            *candidate = Resolve(&document, inventory, species_root);
            preset.preset_content_hash += kTag;
            preset.preset_content_hash += candidate->Identity();
        } else {
            *candidate = Resolve(nullptr, inventory, species_root);
        }
        policy = std::move(candidate);
    } catch (const std::exception& failure) {
        preset = {};
        preset.errors.emplace_back(std::string("Invalid distant policy: ") + failure.what());
    }
    return preset;
}

const char* ContentMismatch(std::string_view local, std::string_view peer) {
    const auto bound = [](std::string_view value) {
        return value.size() == 4 * kDigest + kTag.size() && value.substr(kDigest).starts_with(kTag);
    };
    if (bound(local) != bound(peer))
        return "distant policy identity missing";
    if (bound(local)) {
        const auto a = local.substr(kDigest + kTag.size());
        const auto b = peer.substr(kDigest + kTag.size());
        if (a.substr(kDigest, kDigest) != b.substr(kDigest, kDigest))
            return "creature species identity mismatch";
        if (a.substr(0, kDigest) != b.substr(0, kDigest))
            return "distant policy identity mismatch";
        if (a.substr(2 * kDigest) != b.substr(2 * kDigest))
            return "creature population identity mismatch";
    }
    return "preset content hash mismatch";
}
std::map<std::string, std::uint16_t>
DistantPolicy::SpeciesIndex(const Luminumbra::World::WorldgenDependencySnapshot& inventory) {
    const auto rows = World::CapturedSpeciesRows(inventory);
    if (!rows || rows->size() > kMaxSpecies)
        throw std::invalid_argument("Missing or oversized species inventory");
    std::map<std::string, std::uint16_t> index;
    std::set<std::uint16_t> ids;
    for (const auto& species : *rows) {
        if (!ids.insert(species.species_id).second ||
            !index.emplace(species.name, species.species_id).second)
            throw std::invalid_argument("Duplicate creature species or colliding species ID");
    }
    return index;
}

} // namespace luminumbra::ai
