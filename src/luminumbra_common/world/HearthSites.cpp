#include "HearthSites.h"

#include "../core/JsonCompare.h"
#include "../game/StrictItemJson.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "GameSession.h"
#include "Hearths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace Luminumbra::world {
namespace {
using Json = nlohmann::json;

constexpr std::size_t kMaxRulesBytes = 4096;
// Eight directions around a point, scanned for water.
constexpr auto kDirections = std::to_array<std::array<int, 2>>(
    {{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}});
// Water shows when its surface lies this far over the ground.
constexpr float kWaterDepthM = 0.05f;
// The slope is read over this distance.
constexpr float kSlopeReachM = 1.5f;

struct Field {
    const char* key;
    std::uint32_t HearthSiteRules::*member;
    std::uint32_t least, most;
};
// The woodpile of a hearth is the one limit on `logs`; Hearths::Place refuses more.
constexpr auto kMostLogs = static_cast<std::uint32_t>(kWoodpileLogs);
constexpr auto kFields = std::to_array<Field>({
    {"min_distance_from_start_m", &HearthSiteRules::minDistanceFromStartM, 0, 1000},
    {"search_radius_m", &HearthSiteRules::searchRadiusM, 1, 1000},
    {"grid_step_m", &HearthSiteRules::gridStepM, 1, 64},
    {"max_sites", &HearthSiteRules::maxSites, 0, 8},
    {"min_spacing_m", &HearthSiteRules::minSpacingM, 0, 1000},
    {"water_reach_m", &HearthSiteRules::waterReachM, 1, 200},
    {"bank_min_height_cm", &HearthSiteRules::bankMinHeightCm, 0, 2000},
    {"bank_max_height_cm", &HearthSiteRules::bankMaxHeightCm, 1, 5000},
    {"max_slope_per_mille", &HearthSiteRules::maxSlopePerMille, 0, 2000},
    {"logs", &HearthSiteRules::logs, 1, kMostLogs},
});

bool Wet(const HearthTerrain& terrain, float x, float z) {
    return terrain.WaterLevelAt(x, z) > terrain.HeightAt(x, z) + kWaterDepthM;
}

bool Fits(const HearthSiteRules& rules, const HearthTerrain& terrain, float x, float z) {
    if (Wet(terrain, x, z))
        return false;
    const float ground = terrain.HeightAt(x, z);
    // Level enough: no direction rises or falls faster than the rules allow.
    const float slope = static_cast<float>(rules.maxSlopePerMille) / 1000.0f;
    for (const auto& d : kDirections) {
        const float length = (d[0] != 0 && d[1] != 0) ? 1.41421356f : 1.0f;
        const float run = kSlopeReachM * length;
        const float h = terrain.HeightAt(x + kSlopeReachM * static_cast<float>(d[0]),
                                         z + kSlopeReachM * static_cast<float>(d[1]));
        if (std::fabs(h - ground) > slope * run)
            return false;
        // The bed of the fire is dry all round.
        if (Wet(terrain,
                x + kSlopeReachM * static_cast<float>(d[0]),
                z + kSlopeReachM * static_cast<float>(d[1])))
            return false;
    }
    // Nearest open water within reach, in the eight directions; the bank must stand within
    // the allowed height over it.
    const float reach = static_cast<float>(rules.waterReachM);
    const float minHeight = static_cast<float>(rules.bankMinHeightCm) / 100.0f;
    const float maxHeight = static_cast<float>(rules.bankMaxHeightCm) / 100.0f;
    for (float distance = 1.0f; distance <= reach; distance += 1.0f) {
        for (const auto& d : kDirections) {
            const float length = (d[0] != 0 && d[1] != 0) ? 1.41421356f : 1.0f;
            const float wx = x + distance * static_cast<float>(d[0]) / length;
            const float wz = z + distance * static_cast<float>(d[1]) / length;
            if (!Wet(terrain, wx, wz))
                continue;
            const float over = ground - terrain.WaterLevelAt(wx, wz);
            return over >= minHeight && over <= maxHeight;
        }
    }
    return false;
}

// Sky openness reads the ground out to this far, every kSkyStepM, in the eight directions, from
// this height over the bed.
constexpr float kSkyReachM = 32.0f;
constexpr float kSkyStepM = 2.0f;
constexpr float kSkyEyeM = 1.0f;

class SessionTerrain final : public HearthTerrain {
public:
    explicit SessionTerrain(const Systems::SHIELD_WorldSystem& world)
        : m_world(world) {}
    float HeightAt(float x, float z) const override {
        return m_world.GetTerrainHeightAt(x, z);
    }
    float WaterLevelAt(float x, float z) const override {
        return m_world.GeneratedWaterAt(x, z).level;
    }

private:
    const Systems::SHIELD_WorldSystem& m_world;
};
} // namespace

bool HearthSiteRules::Parse(std::string_view bytes, HearthSiteRules& out, std::string& error) {
    error.clear();
    try {
        if (bytes.size() > kMaxRulesBytes)
            throw std::invalid_argument("hearth site rules are too large");
        const auto document = luminumbra::game::detail::ParseUniqueKeys(bytes);
        if (!document.is_object() || !document.contains("schema") ||
            !Core::JsonEquals(document.at("schema"), kSchema))
            throw std::invalid_argument("unknown hearth site schema");
        if (document.size() != kFields.size() + 1)
            throw std::invalid_argument("hearth site rules have a missing or unknown key");
        HearthSiteRules rules;
        for (const auto& field : kFields) {
            if (!document.contains(field.key))
                throw std::invalid_argument(std::string("missing ") + field.key);
            const auto& value = document.at(field.key);
            if (!value.is_number_unsigned() || value.get<std::uint64_t>() < field.least ||
                value.get<std::uint64_t>() > field.most)
                throw std::invalid_argument(std::string(field.key) + " is out of range (" +
                                            std::to_string(field.least) + ".." +
                                            std::to_string(field.most) + ")");
            rules.*(field.member) = value.get<std::uint32_t>();
        }
        if (rules.bankMinHeightCm >= rules.bankMaxHeightCm)
            throw std::invalid_argument("the bank height range is empty");
        if (rules.minDistanceFromStartM >= rules.searchRadiusM)
            throw std::invalid_argument("the search ring is empty");
        out = rules;
        return true;
    } catch (const std::exception& exception) {
        error = exception.what();
        return false;
    }
}

bool HearthSiteRules::Load(const std::filesystem::path& root,
                           HearthSiteRules& out,
                           std::string& error) {
    std::ifstream file(root / kRelativePath, std::ios::binary);
    if (!file) {
        error = "hearth site rules are missing";
        return false;
    }
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return Parse(bytes, out, error);
}

std::uint32_t HearthSkyOpenMilli(const HearthTerrain& terrain, float x, float z) {
    const float eye = terrain.HeightAt(x, z) + kSkyEyeM;
    float blocked = 0.0f;
    for (const auto& d : kDirections) {
        const float length = (d[0] != 0 && d[1] != 0) ? 1.41421356f : 1.0f;
        float tallest = 0.0f; // the steepest rise of the horizon, rise over run
        for (float run = kSkyStepM; run <= kSkyReachM; run += kSkyStepM) {
            const float rise = terrain.HeightAt(x + run * static_cast<float>(d[0]) / length,
                                                z + run * static_cast<float>(d[1]) / length) -
                               eye;
            tallest = std::max(tallest, rise / run);
        }
        // The share of the sky that this horizon hides, the sine of its angle. Only the four
        // basic operations and a square root are used, which every machine rounds the same.
        blocked += tallest / std::sqrt(1.0f + tallest * tallest);
    }
    const float open = 1.0f - blocked / static_cast<float>(kDirections.size());
    return static_cast<std::uint32_t>(std::lround(std::clamp(open, 0.0f, 1.0f) * 1000.0f));
}

std::vector<glm::vec3> FindHearthSites(const HearthSiteRules& rules,
                                       const HearthTerrain& terrain,
                                       float startX,
                                       float startZ) {
    std::vector<glm::vec3> sites;
    if (rules.maxSites == 0 || rules.gridStepM == 0)
        return sites;
    const auto step = static_cast<std::int64_t>(rules.gridStepM);
    const auto radius = static_cast<std::int64_t>(rules.searchRadiusM);
    const auto nearest = static_cast<std::int64_t>(rules.minDistanceFromStartM);
    const auto spacing = static_cast<double>(rules.minSpacingM);
    const auto rings = radius / step;
    // Square rings outward from the start, each walked in a fixed order.
    for (std::int64_t ring = 0; ring <= rings && sites.size() < rules.maxSites; ++ring) {
        for (std::int64_t row = -ring; row <= ring && sites.size() < rules.maxSites; ++row) {
            const bool edgeRow = (row == -ring || row == ring);
            const std::int64_t stride = edgeRow ? 1 : std::max<std::int64_t>(1, 2 * ring);
            for (std::int64_t col = -ring; col <= ring; col += stride) {
                const auto dx = col * step;
                const auto dz = row * step;
                const double away = std::hypot(static_cast<double>(dx), static_cast<double>(dz));
                if (away > static_cast<double>(radius) || away < static_cast<double>(nearest))
                    continue;
                const float x = startX + static_cast<float>(dx);
                const float z = startZ + static_cast<float>(dz);
                if (!Fits(rules, terrain, x, z))
                    continue;
                const glm::vec3 at{x, terrain.HeightAt(x, z), z};
                const bool apart = std::ranges::all_of(sites, [&](const glm::vec3& other) {
                    return std::hypot(static_cast<double>(other.x - at.x),
                                      static_cast<double>(other.z - at.z)) >= spacing;
                });
                if (!apart)
                    continue;
                sites.push_back(at);
                if (sites.size() >= rules.maxSites)
                    break;
            }
        }
    }
    return sites;
}

std::size_t
LayHearthSites(GameSession& session, const HearthSiteRules& rules, float startX, float startZ) {
    auto* hearths = session.Fires();
    auto* world = session.GetWorldSystem();
    if (hearths == nullptr || world == nullptr)
        return 0;
    const SessionTerrain terrain(*world);
    std::size_t placed = 0;
    for (const auto& site : FindHearthSites(rules, terrain, startX, startZ))
        placed += hearths->Place(site, HearthSkyOpenMilli(terrain, site.x, site.z), rules.logs).ok()
                      ? 1u
                      : 0u;
    return placed;
}

} // namespace Luminumbra::world
