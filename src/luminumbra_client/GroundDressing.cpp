#include "GroundDressing.h"

#include "luminumbra_common/core/IntegerPrimitives.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client {

namespace {

constexpr int kEcotopeCell = World::EcotopePlacement::cellMetres;
constexpr int kCellMetres = static_cast<int>(World::kScatterCellSize);
static_assert(kCellMetres % kEcotopeCell == 0);
// Habitat is read once for each square of this size. It bounds the world reads of a cell.
constexpr int kHabitatSquare = 16;
constexpr float kMaxSlope = 1.1f;
constexpr float kDryMargin = 0.2f;
constexpr const char* kPlaceScenes = "place_scenes";
// Keeps the scene beside a structure apart from a wild scene on the same metre.
constexpr std::uint32_t kPlaceOrdinals = kEcotopeCell * kEcotopeCell;

// EcotopeSample::weights, the "channel" of an ecotope.
enum Channel : std::size_t {
    Everywhere,
    Waterside,
    Slope,
    Vegetated,
};

std::uint8_t Weight(float share) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(share, 0.0f, 1.0f) * 255.0f));
}

World::EcotopeSample Habitat(const ScatterQueries& queries, float x, float z) {
    World::EcotopeSample sample;
    if (!queries.biome_id)
        return sample;
    sample.biome = queries.biome_id(x, z);
    if (sample.biome == World::kNoBiome)
        return sample;
    const float above = queries.terrain_height(x, z) - queries.water_level(x, z);
    sample.weights[Everywhere] = 255;
    // Full on the bank, gone four metres above the water.
    sample.weights[Waterside] = Weight((4.0f - above) / 3.0f);
    sample.weights[Slope] = Weight(0.15f + 1.4f * World::GradientSlope(queries, x, z));
    sample.weights[Vegetated] = Weight(queries.vegetation_density(x, z));
    return sample;
}

float Scale(const std::array<double, 2>& range, std::uint64_t seed) {
    return std::lerp(static_cast<float>(range[0]),
                     static_cast<float>(range[1]),
                     World::ScatterUnit(World::ScatterMix(seed ^ 0x7363616C65ull)));
}

std::string ReadText(const std::filesystem::path& path, const World::WorldgenFileReader& read) {
    std::string text;
    if (!read(path, text))
        throw std::invalid_argument("cannot read " + path.string());
    return text;
}

} // namespace

// Puts parts on the ground of one cell.
struct GroundDressing::Ground {
    const ScatterQueries& queries;
    const Parts& parts;
    std::vector<ScatterPlacement> out;

    void put(const std::string& name, float x, float z, float scale, glm::quat rotation) {
        const auto& part = parts.at(name);
        const float height = queries.terrain_height(x, z);
        const float driest = queries.water_level(x, z) + kDryMargin;
        if (height <= driest || World::GradientSlope(queries, x, z) > kMaxSlope)
            return;
        // Empty over a cave mouth and inside a structure.
        const auto surface = World::PropGround(queries, x, height, z);
        if (!surface || *surface <= driest)
            return;
        ScatterPlacement placement;
        placement.settle = part.sink * scale;
        placement.position = {x, *surface - placement.settle, z};
        placement.scale = glm::vec3(scale);
        placement.rotation = rotation;
        placement.part = part.index;
        placement.surface = {x, *surface, z};
        out.push_back(placement);
    }
};

GroundDressing GroundDressing::Load(const std::filesystem::path& data,
                                    const World::BiomeTable& biomes,
                                    Parts parts,
                                    Places places,
                                    const World::WorldgenFileReader& read) try {
    GroundDressing result;
    result.m_parts = std::move(parts);
    result.m_places = std::move(places);
    const auto scene_path = [&](const std::string& id) {
        return data / "vignettes" / (id + ".json");
    };
    // A pool holds meshes, or scenes named after their file.
    const auto has_part = [&](const std::string& part) {
        std::string text;
        return result.m_parts.contains(part) || read(scene_path(part), text);
    };
    result.m_sets = Authoring::LoadVariationSets(
        ReadText(data / "variation_sets/ground.json", read), "atlas", has_part);
    for (const auto& [id, set] : result.m_sets.sets) {
        for (const auto& entry : set->pool) {
            if (result.m_parts.contains(entry.part) || result.m_scenes.contains(entry.part))
                continue;
            const auto text = ReadText(scene_path(entry.part), read);
            Scene scene{.vignette = Props::Vignette::Load(text, result.m_sets),
                        .scale_by_slot = {}};
            const auto rows = nlohmann::json::parse(text);
            for (const auto& row : rows.at("slots")) {
                const auto& pool =
                    *result.m_sets.vignetteSlots.at(row.at("pool").get<std::string>());
                for (const auto& piece : pool.pool) {
                    if (!result.m_parts.contains(piece.part))
                        throw std::invalid_argument("scene " + entry.part + " holds a scene");
                }
                scene.scale_by_slot.emplace(row.at("id").get<std::string>(), pool.scaleRange);
            }
            result.m_scenes.emplace(entry.part, std::move(scene));
        }
    }
    const std::array files{data / "ecotopes/ground.json"};
    // Drawn only: no part collides, drops anything or is stored.
    result.m_rules = World::EcotopeRules::Load(
        files,
        biomes,
        result.m_sets,
        [](const std::string&) { return luminumbra::mods::ModTier::ClientCosmetic; },
        read);
    const auto beside = result.m_sets.sets.find(kPlaceScenes);
    if (beside == result.m_sets.sets.end() ||
        !std::ranges::all_of(beside->second->pool, [&](const auto& entry) {
            return result.m_scenes.contains(entry.part);
        }))
        throw std::invalid_argument("place_scenes must name scenes");
    return result;
} catch (const nlohmann::json::exception& error) {
    throw std::invalid_argument(std::string("invalid ground dressing: ") + error.what());
}

void GroundDressing::arrange(const std::string& name,
                             std::uint64_t seed,
                             int x,
                             int z,
                             std::uint32_t ordinal_base,
                             Ground& ground) const {
    const auto& scene = m_scenes.at(name);
    Props::VignetteSite site;
    site.seed = seed;
    site.revision = 1;
    site.cellX = Core::FloorDiv(x, kEcotopeCell);
    site.cellZ = Core::FloorDiv(z, kEcotopeCell);
    const int local_x = x - site.cellX * kEcotopeCell;
    const int local_z = z - site.cellZ * kEcotopeCell;
    site.ordinal = ordinal_base + static_cast<std::uint32_t>(local_x * kEcotopeCell + local_z);
    // A vignette arranges itself around the middle of its cell. Move it to the site.
    const std::int64_t shift_x = 1000LL * (local_x - kEcotopeCell / 2);
    const std::int64_t shift_z = 1000LL * (local_z - kEcotopeCell / 2);
    const auto support = [&](Props::SupportRule rule,
                             std::string_view,
                             const Props::PositionMm& at) -> std::optional<Props::PositionMm> {
        if (rule != Props::SupportRule::Ground)
            return std::nullopt;
        return Props::PositionMm{at[0] + shift_x, 0, at[2] + shift_z};
    };
    std::uint64_t index = 0;
    for (const auto& piece : scene.vignette.cosmetics(site, support)) {
        const auto key = World::ScatterKey(seed, x, z, 0x7363656E65ull + ordinal_base + index++);
        ground.put(
            piece.part,
            static_cast<float>(static_cast<double>(piece.position[0]) * 0.001),
            static_cast<float>(static_cast<double>(piece.position[2]) * 0.001),
            Scale(scene.scale_by_slot.at(piece.slot), key),
            glm::quat(piece.rotation[3], piece.rotation[0], piece.rotation[1], piece.rotation[2]));
    }
}

std::vector<ScatterPlacement>
GroundDressing::cell(std::uint64_t seed, ScatterCell cell, const ScatterQueries& queries) const {
    constexpr int kFarthest = 200'000; // cells; the ecotope lattice ends a little further out
    if (std::abs(cell.x) > kFarthest || std::abs(cell.z) > kFarthest)
        return {};
    const auto scope = queries.read_scope ? queries.read_scope() : nullptr;
    Ground ground{.queries = queries, .parts = m_parts, .out = {}};

    // Scenes beside structures come first, so a full cell drops loose cover instead.
    const int left = cell.x * kCellMetres;
    const int back = cell.z * kCellMetres;
    if (m_places) {
        const auto& scenes = *m_sets.sets.at(kPlaceScenes);
        for (const auto& place : m_places(left, back, left + kCellMetres, back + kCellMetres)) {
            const auto key =
                World::ScatterKey(seed, place.position.x, place.position.z, 0x706C616365ull);
            arrange(scenes.select(key).part,
                    seed,
                    place.position.x,
                    place.position.z,
                    kPlaceOrdinals,
                    ground);
        }
    }

    std::map<std::pair<int, int>, World::EcotopeSample> habitats;
    const auto sampler = [&](int x, int z) {
        const std::pair square{Core::FloorDiv(x, kHabitatSquare),
                               Core::FloorDiv(z, kHabitatSquare)};
        const auto [at, fresh] = habitats.try_emplace(square);
        if (fresh)
            at->second = Habitat(queries,
                                 (static_cast<float>(square.first) + 0.5f) * kHabitatSquare,
                                 (static_cast<float>(square.second) + 0.5f) * kHabitatSquare);
        return at->second;
    };
    constexpr int kAcross = kCellMetres / kEcotopeCell;
    auto sites =
        m_rules.client(seed, {cell.x * kAcross, cell.z * kAcross, kAcross, kAcross}, sampler);
    const auto rules = m_rules.descriptions();
    sites.observe([&](const World::EcotopeSite& site, std::size_t rule) {
        if (m_scenes.contains(site.part)) {
            arrange(site.part, seed, site.x, site.z, 0, ground);
            return;
        }
        // The lattice has 2 m squares. Stay inside the square, off its centre.
        const auto roll = [&](std::uint64_t salt) {
            return World::ScatterUnit(World::ScatterMix(site.seed ^ salt));
        };
        constexpr float kTau = 6.2831853f;
        ground.put(site.part,
                   static_cast<float>(site.x) + 1.8f * (roll(1) - 0.5f),
                   static_cast<float>(site.z) + 1.8f * (roll(2) - 0.5f),
                   Scale(m_sets.sets.at(rules[rule].pool)->scaleRange, site.seed),
                   glm::angleAxis(roll(3) * kTau, glm::vec3(0.0f, 1.0f, 0.0f)));
    });
    while (!sites.done())
        sites.step();

    const auto limit = static_cast<std::size_t>(ScatterRule(ScatterLayer::Dressing).max_per_cell);
    if (ground.out.size() > limit)
        ground.out.resize(limit);
    return std::move(ground.out);
}

} // namespace Luminumbra::Client
