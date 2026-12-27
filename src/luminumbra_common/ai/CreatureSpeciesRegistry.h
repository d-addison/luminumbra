#pragma once

// data-driven CREATURE SPECIES REGISTRY. Mirrors foliage::SpeciesRegistry:
// the engine stays GENERIC and a creature species is DATA (data/common/creatures/
// species/*.json) — a stable name (-> CreatureSpeciesId16), a player-facing display
// name, a predator/prey role, a rarity weight, and a base body colour. Spawning and
// audio resolve a species_id through this registry, and
// procedural-creature appearance seeds its recolor from base_color and morphs
// from the genome ranges this registry will grow.
//
// DETERMINISM: loading is pure file I/O and computes ids via the same FNV-1a name hash
// the spawn sites use (Components::CreatureSpeciesId16). LoadFromDirectory sorts the
// directory entries by filename before parsing, so the loaded table is a PURE FUNCTION of
// the file CONTENT — never of filesystem iteration order. The registry itself touches no
// entt registry and no world_hash — it is content metadata the client + spawners read;
// the per-species behaviour blocks (: "brain" IAUS overrides +
// "genome_ranges") default to the compiled constants, so a world with NO species JSON —
// or JSON that omits/matches the defaults — resolves a table byte-identical to the
// compiled-in behaviour. Any FUTURE field the sim consumes as an integer (tick counts,
// counts) must be parsed as an integer (get<std::uint32_t>), never via a float round-trip.

#include "../core/CaptureContentPaths.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

#include <entt/entity/registry.hpp>

#include "../components/CreatureComponents.h"
#include "../components/MortalComponents.h"
#include "../core/FilesystemPath.h"
#include "../world/WorldgenDependencySnapshot.h"
#include "../world/WorldgenFileReader.h"
#include "CreatureBrain.h" // CreatureBrainParams (per-species IAUS overrides)
#include "CreatureFlightParams.h"
#include "CreatureGenome.h" // SpeciesGenomeRanges (per-species gene bounds)
#include "LifeStage.h"

namespace luminumbra::ai {

namespace Comp = ::Luminumbra::Components;

// One creature species template. `id` is the stable name (the FNV key every spawner
// agrees on); everything else is presentation/content metadata.
struct CreatureSpecies {
    std::string id;           // stable species name, e.g. "deer"
    std::string display_name; // player-facing, e.g. "Deer"
    bool predator = false;    // role default (prey unless stated)
    bool nocturnal = false;   // active by night (sleeps by day); data-driven so a
                              // new species can be nocturnal without a client recompile
    float rarity = 0.5f;      // [0,1] discovery prestige (content hook)
    float base_color[3] = {0.45f, 0.42f, 0.38f}; //  recolor seed (linear RGB)
    // Biomes this species inhabits (by biome name, e.g. "wetland"). EMPTY = lives
    // anywhere (a generalist), so undated/legacy data still spawns everywhere.
    std::vector<std::string> biomes;

    // ---: per-species BEHAVIOUR data. Both blocks default to the
    // compiled constants (CreatureBrainParams{} == the DecideCreatureAction literals;
    // SpeciesGenomeRanges{} == CreatureGeneBounds+CreatureSensoryGeneBounds), so a
    // species JSON that omits them — and every legacy/shipped file — loads a table entry
    // byte-identical to the compiled-in behaviour. ---
    CreatureBrainParams brain;         // IAUS action weights + flee curve shape
    SpeciesGenomeRanges genome_ranges; // mutation/crossover clamp bands per gene
    // Flight data. Empty = the species never leaves the ground (and gets no flight state).
    std::optional<CreatureFlightParams> flight;
    std::optional<GrowthProfile> growth;

    // The spawn key — FNV-1a of `id`, identical to the value spawn sites stamp
    // onto CreatureComponent::species_id.
    [[nodiscard]] std::uint16_t species_id() const {
        return Comp::CreatureSpeciesId16(id.c_str());
    }
    // Does this species live in `biome`? A generalist (empty list) lives everywhere.
    [[nodiscard]] bool lives_in(const std::string& biome) const {
        if (biomes.empty())
            return true;
        for (const std::string& b : biomes)
            if (b == biome)
                return true;
        return false;
    }
};

[[nodiscard]] inline GrowthPose GrowthOf(const CreatureSpecies* species,
                                         const Comp::MortalComponent* life) {
    if (!species || !species->growth || !life || life->lifespan_ticks == kEndlessLifespan)
        return {};
    return species->growth->At(life->age_ticks, life->lifespan_ticks);
}

// The body an animal has inside the simulation. Growth is simulated only in worlds whose
// animals live natural lifetimes (`ReproductionTuning::NaturalLifetimes`); every other world
// keeps its fixed adults, so recorded worlds replay as they were.
[[nodiscard]] inline GrowthPose
SimGrowthOf(bool natural_lives, const CreatureSpecies* species, const Comp::MortalComponent* life) {
    return natural_lives ? GrowthOf(species, life) : GrowthPose{};
}

// The strike capsule of an animal with a growth body: the dimensions its physics avatar has, and a
// mass that grows with its volume. `scale` is the animal's own size gene, `adult_mass_g` the mass
// of an average adult.
struct GrowthCapsule {
    std::int32_t height_mm = 0;
    std::int32_t radius_mm = 0;
    std::uint32_t mass_g = 0;
};

[[nodiscard]] inline GrowthCapsule
GrowthCapsuleOf(const GrowthPose& pose, double scale, double adult_mass_g) {
    const double size = pose.size / 1000.0;
    return {pose.height_mm,
            pose.radius_mm,
            static_cast<std::uint32_t>(std::lround(adult_mass_g * scale * size * size * size))};
}

inline bool ParseGrowth(const nlohmann::json& row, GrowthProfile& output) {
    using Json = nlohmann::json;
    const auto read = [](const Json& object, const char* key, int lo, int hi, auto& field) {
        const auto it = object.find(key);
        if (it == object.end() || !it->is_number_unsigned())
            return false;
        const auto value = it->get<std::uint64_t>();
        if (value < static_cast<unsigned>(lo) || value > static_cast<unsigned>(hi))
            return false;
        field = static_cast<int>(value);
        return true;
    };
    const auto pose = [&](const char* key, GrowthPose& p) {
        const auto it = row.find(key);
        if (it == row.end() || !it->is_object() || it->size() != 11)
            return false;
        const auto& data = *it;
        return read(data, "size", 200, 1500, p.size) && read(data, "head", 500, 1500, p.head) &&
               read(data, "legs", 500, 1500, p.legs) && read(data, "trunk", 500, 1500, p.trunk) &&
               read(data, "coat", 0, 1500, p.coat) && read(data, "speed", 100, 1000, p.speed) &&
               read(data, "gait", 500, 1800, p.gait) && read(data, "voice", 100, 1400, p.voice) &&
               read(data, "height_mm", 250, 3000, p.height_mm) &&
               read(data, "eye_mm", 50, p.height_mm, p.eye_mm) &&
               read(data, "radius_mm", 60, std::min(800, (p.height_mm - 2) / 2), p.radius_mm);
    };
    GrowthProfile profile;
    if (!row.is_object() || row.size() != 7 ||
        !read(row, "lifespan", 500, 2000, profile.lifespan) ||
        !read(row, "maturity_percent", 5, 50, profile.maturity_percent) ||
        !read(row, "old_percent", 55, 95, profile.old_percent) ||
        !read(row, "follow_m", 0, 32, profile.follow_m) || !pose("young", profile.young) ||
        !pose("adult", profile.adult) || !pose("old", profile.old) ||
        profile.young.size >= profile.adult.size)
        return false;
    output = profile;
    return true;
}

// Parse ONE species from JSON. Only a non-empty string `id` is required; everything else
// defaults. `display_name` falls back to the id when absent.
[[nodiscard]] inline bool
ParseCreatureSpecies(const nlohmann::json& j, CreatureSpecies& out, std::string& err) {
    out = CreatureSpecies{};
    if (!j.contains("id") || !j.at("id").is_string() || j.at("id").get<std::string>().empty()) {
        err = "creature species missing a non-empty string 'id'";
        return false;
    }
    out.id = j.at("id").get<std::string>();
    out.display_name = out.id;
    if (j.contains("display_name") && j.at("display_name").is_string())
        out.display_name = j.at("display_name").get<std::string>();
    if (j.contains("predator") && j.at("predator").is_boolean())
        out.predator = j.at("predator").get<bool>();
    if (j.contains("nocturnal") && j.at("nocturnal").is_boolean())
        out.nocturnal = j.at("nocturnal").get<bool>();
    if (j.contains("rarity") && j.at("rarity").is_number()) {
        float r = j.at("rarity").get<float>();
        out.rarity = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
    }
    if (j.contains("base_color") && j.at("base_color").is_array() &&
        j.at("base_color").size() >= 3) {
        for (std::size_t i = 0; i < 3; ++i)
            out.base_color[i] = j.at("base_color")[i].get<float>();
    }
    if (j.contains("biomes") && j.at("biomes").is_array()) {
        for (const auto& b : j.at("biomes"))
            if (b.is_string())
                out.biomes.push_back(b.get<std::string>());
    }

    // ---: optional per-species behaviour overrides. Lenient like the
    // fields above: only well-typed entries apply; anything absent/malformed keeps the
    // compiled default, so a partial override is safe and an empty/absent block is
    // byte-identical to no JSON at all. ---
    if (j.contains("brain") && j.at("brain").is_object()) {
        const nlohmann::json& b = j.at("brain");
        auto num = [&b](const char* key, float fallback) -> float {
            return (b.contains(key) && b.at(key).is_number()) ? b.at(key).get<float>() : fallback;
        };
        out.brain.wander_weight = num("wander_weight", out.brain.wander_weight);
        out.brain.rest_weight = num("rest_weight", out.brain.rest_weight);
        out.brain.sleep_weight = num("sleep_weight", out.brain.sleep_weight);
        out.brain.hunt_weight = num("hunt_weight", out.brain.hunt_weight);
        out.brain.flee_weight = num("flee_weight", out.brain.flee_weight);
        out.brain.graze_weight = num("graze_weight", out.brain.graze_weight);
        out.brain.flee_logistic_m = num("flee_logistic_m", out.brain.flee_logistic_m);
        out.brain.flee_logistic_c = num("flee_logistic_c", out.brain.flee_logistic_c);
    }
    if (j.contains("genome_ranges") && j.at("genome_ranges").is_object()) {
        const nlohmann::json& g = j.at("genome_ranges");
        // A range entry is a 2-element numeric [lo, hi] array with lo <= hi; anything else
        // (wrong type, wrong arity, inverted band) is ignored and the canonical bound holds.
        auto bound = [&g](const char* key, GeneBound fallback) -> GeneBound {
            if (!g.contains(key) || !g.at(key).is_array() || g.at(key).size() != 2)
                return fallback;
            const nlohmann::json& r = g.at(key);
            if (!r[0].is_number() || !r[1].is_number())
                return fallback;
            const float lo = r[0].get<float>();
            const float hi = r[1].get<float>();
            if (!(lo <= hi))
                return fallback; // also rejects NaN
            return GeneBound{lo, hi};
        };
        // Key -> index map mirrors CreatureGenomeToGenes / CreatureSensoryToGenes order.
        out.genome_ranges.core[0] = bound("move_speed", out.genome_ranges.core[0]);
        out.genome_ranges.core[1] = bound("vigilance", out.genome_ranges.core[1]);
        out.genome_ranges.core[2] = bound("hunger_threshold", out.genome_ranges.core[2]);
        out.genome_ranges.core[3] = bound("size_scale", out.genome_ranges.core[3]);
        out.genome_ranges.sensory[0] = bound("vision_cos_half_fov", out.genome_ranges.sensory[0]);
        out.genome_ranges.sensory[1] = bound("vision_range", out.genome_ranges.sensory[1]);
        out.genome_ranges.sensory[2] = bound("hearing_range", out.genome_ranges.sensory[2]);
    }
    if (j.contains("growth")) {
        GrowthProfile profile;
        if (!ParseGrowth(j.at("growth"), profile)) {
            err = "invalid growth profile for " + out.id;
            return false;
        }
        out.growth = profile;
    }
    // The `flight` block is strict, unlike the lenient blocks above: a malformed block would
    // otherwise silently ground the species, so the species is refused with the reason.
    if (j.contains("flight")) {
        CreatureFlightParams params;
        std::string reason;
        if (!ParseCreatureFlight(j.at("flight"), params, reason)) {
            err = "creature species '" + out.id + "': " + reason;
            return false;
        }
        out.flight = params;
    }
    return true;
}

class CreatureSpeciesRegistry {
public:
    // Add a species from raw JSON text (the unit-testable path; no filesystem).
    bool AddFromJsonText(const std::string& text, std::string& err) {
        try {
            CreatureSpecies s;
            if (!ParseCreatureSpecies(nlohmann::json::parse(text), s, err))
                return false;
            m_species.push_back(std::move(s));
            return true;
        } catch (const std::exception& e) {
            err = std::string("creature species JSON parse error: ") + e.what();
            return false;
        }
    }

    // Load every immediate regular *.json under `dir` in UTF-8 filename order.
    // Parse failures warn and skip. I/O failures append diagnostics and set io_failed;
    // invalid UTF-8 filenames also fail the scan before any reads or registry changes.
    // A failed scan reads no files and leaves the registry unchanged. Reader/iterator
    // exceptions are contained here, including for callers that omit io_failed.
    // The reader observes the exact bytes parsed. The iterator type and status reader
    // permit deterministic failure coverage without relying on native permissions.
    template<typename DirectoryIterator = std::filesystem::directory_iterator>
    std::size_t LoadFromDirectory(const std::filesystem::path& dir,
                                  std::vector<std::string>& errors,
                                  const ::Luminumbra::World::WorldgenFileReader& read_file =
                                      ::Luminumbra::World::ReadWorldgenFile,
                                  bool* io_failed = nullptr,
                                  const ::Luminumbra::World::WorldgenFileStatusReader& read_status =
                                      ::Luminumbra::World::ReadWorldgenSymlinkStatus) {
        if (io_failed != nullptr)
            *io_failed = false;
        const std::size_t original_size = m_species.size();
        const auto report_io_failure = [&](const std::string& message) {
            if (io_failed != nullptr)
                *io_failed = true;
            errors.push_back(message);
        };
        try {
            if (!Luminumbra::Filesystem::capture_content_paths().allows(dir)) {
                report_io_failure("creature species directory escapes capture content trees");
                return 0;
            }
            std::error_code ec;
            auto status = read_status(dir, ec);
            if (!ec && std::filesystem::is_symlink(status))
                status = std::filesystem::status(dir, ec);
            if (ec || !std::filesystem::is_directory(status)) {
                report_io_failure("creature species directory unavailable: " +
                                  ::Luminumbra::Filesystem::GenericUtf8PathString(dir));
                return 0;
            }
            std::vector<std::filesystem::path> files;
            DirectoryIterator current(dir, ec);
            const DirectoryIterator end;
            if (ec) {
                report_io_failure("cannot enumerate creature species directory: " +
                                  ::Luminumbra::Filesystem::GenericUtf8PathString(dir) + ": " +
                                  ec.message());
                return 0;
            }
            while (current != end) {
                const auto& entry = *current;
                const bool regular = entry.is_regular_file(ec);
                if (ec) {
                    report_io_failure(
                        "cannot inspect creature species entry: " +
                        ::Luminumbra::Filesystem::GenericUtf8PathString(entry.path()) + ": " +
                        ec.message());
                    return 0;
                }
                if (regular && entry.path().extension() == ".json") {
                    const auto filename =
                        ::Luminumbra::Filesystem::GenericUtf8PathString(entry.path().filename());
                    if (!::Luminumbra::World::IsValidDependencyPathUtf8(filename)) {
                        report_io_failure("creature species filename is not valid UTF-8");
                        return 0;
                    }
                    if (::Luminumbra::Filesystem::capture_content_paths().active()) {
                        // Discovery must refuse before invoking observers or mutating
                        // the registry. The reader below independently verifies its
                        // own byte-consuming handle through ReadWorldgenFile.
                        const ::Luminumbra::Filesystem::VerifiedFileInput opened(
                            entry.path(),
                            ::Luminumbra::Filesystem::VerifiedFileInput::Kind::File,
                            &::Luminumbra::Filesystem::capture_content_paths());
                    }
                    files.push_back(entry.path());
                }
                current.increment(ec);
                if (ec) {
                    report_io_failure("cannot advance creature species directory: " +
                                      ::Luminumbra::Filesystem::GenericUtf8PathString(dir) + ": " +
                                      ec.message());
                    return 0;
                }
            }
            std::sort(files.begin(), files.end(), [](const auto& first, const auto& second) {
                return ::Luminumbra::Filesystem::GenericUtf8PathString(first.filename()) <
                       ::Luminumbra::Filesystem::GenericUtf8PathString(second.filename());
            });
            std::size_t loaded = 0;
            for (const auto& f : files) {
                std::string bytes;
                if (!read_file(f, bytes)) {
                    report_io_failure("cannot read " +
                                      ::Luminumbra::Filesystem::GenericUtf8PathString(f));
                    if (::Luminumbra::Filesystem::capture_content_paths().active()) {
                        ::Luminumbra::Filesystem::capture_content_paths().refuse();
                        m_species.resize(original_size);
                        return 0;
                    }
                    continue;
                }
                std::string err;
                if (AddFromJsonText(bytes, err))
                    ++loaded;
                else
                    errors.push_back(::Luminumbra::Filesystem::GenericUtf8PathString(f.filename()) +
                                     ": " + err);
            }
            return loaded;
        } catch (const std::exception& error) {
            m_species.resize(original_size);
            report_io_failure("creature species directory load failed: " +
                              std::string(error.what()));
        } catch (...) {
            m_species.resize(original_size);
            report_io_failure("creature species directory load failed: unknown exception");
        }
        return 0;
    }

    // Resolve by stable id-16 (the value carried on CreatureComponent::species_id).
    [[nodiscard]] const CreatureSpecies* Find(std::uint16_t id16) const {
        for (const auto& s : m_species)
            if (s.species_id() == id16)
                return &s;
        return nullptr;
    }
    [[nodiscard]] const CreatureSpecies* FindByName(const std::string& id) const {
        for (const auto& s : m_species)
            if (s.id == id)
                return &s;
        return nullptr;
    }
    // Display name for a captured species id, or a stable "Species #<id>" fallback for an
    // unregistered creature so the UI never shows a blank.
    [[nodiscard]] std::string DisplayName(std::uint16_t id16) const {
        if (const CreatureSpecies* s = Find(id16))
            return s->display_name;
        return "Species #" + std::to_string(static_cast<unsigned>(id16));
    }

    [[nodiscard]] std::size_t size() const {
        return m_species.size();
    }
    [[nodiscard]] const std::vector<CreatureSpecies>& all() const {
        return m_species;
    }

    // The species that inhabit `biome` (generalists included), in registry order.
    [[nodiscard]] std::vector<const CreatureSpecies*>
    SpeciesInBiome(const std::string& biome) const {
        std::vector<const CreatureSpecies*> out;
        for (const auto& s : m_species)
            if (s.lives_in(biome))
                out.push_back(&s);
        return out;
    }

    // Deterministically pick the `pick`-th species (modulo count) that inhabits `biome`.
    // Returns nullptr only when NO species (not even a generalist) matches — callers fall
    // back to the full roster. Pure: `pick` selects, no rng.
    [[nodiscard]] const CreatureSpecies* SelectForBiome(const std::string& biome,
                                                        std::size_t pick) const {
        const std::vector<const CreatureSpecies*> in = SpeciesInBiome(biome);
        if (in.empty())
            return nullptr;
        return in[pick % in.size()];
    }

private:
    std::vector<CreatureSpecies> m_species;
};

// How fast an animal moves compared with its adult self, as a multiplier. Motion hosts apply it
// once, to the final wish velocity, after every steering source has contributed.
[[nodiscard]] inline float GrowthSpeedOf(const entt::registry& registry,
                                         entt::entity entity,
                                         const CreatureSpeciesRegistry* species,
                                         bool natural_lives) {
    if (!natural_lives || !species)
        return 1.0f;
    const auto* creature = registry.try_get<Comp::CreatureComponent>(entity);
    if (!creature)
        return 1.0f;
    const auto pose = GrowthOf(species->Find(creature->species_id),
                               registry.try_get<Comp::MortalComponent>(entity));
    return static_cast<float>(pose.speed) / 1000.0f;
}

} // namespace luminumbra::ai
