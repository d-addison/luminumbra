#include "WorldKitDraws.h"

#include "ModelDetail.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Rendering {
namespace {

// Reselecting for every centimetre of movement would rebuild the snapshot each frame.
constexpr double kMoveMetres = 1.0;

std::size_t Triangles(const StaticDrawSnapshot& draws) {
    std::size_t total = 0;
    for (const auto& draw : draws.draws)
        total += draw.mesh->indices.size() / 3;
    return total;
}

StaticMatrix4 Placement(const KitSite& site) {
    const double c = std::cos(site.yaw) * site.scale;
    const double s = std::sin(site.yaw) * site.scale;
    const double y = site.ground.y - site.sink - site.model->bottom * site.scale;
    return {c, 0, -s, 0, 0, site.scale, 0, 0, s, 0, c, 0, site.ground.x, y, site.ground.z, 1};
}

std::string InstanceId(KitChannel channel, std::uint64_t id) {
    const char* prefix = "world:structure:";
    if (channel == KitChannel::Rock)
        prefix = "world:rock:";
    else if (channel == KitChannel::Plant)
        prefix = "world:plant:";
    return prefix + std::to_string(id);
}

bool SameView(const LodView& a, const LodView& b) {
    return a.focalPixels == b.focalPixels && a.policy.bias == b.policy.bias &&
           a.policy.coarsePlacedHeroes == b.policy.coarsePlacedHeroes;
}

} // namespace

std::shared_ptr<const StaticDrawSnapshot>
WithPlantWind(std::shared_ptr<const StaticDrawSnapshot> part) {
    double bottom = std::numeric_limits<double>::max(), top = -bottom;
    const auto height = [](const StaticDraw& draw, const StaticVertex& vertex) {
        const auto& p = vertex.position;
        return draw.model[1] * p[0] + draw.model[5] * p[1] + draw.model[9] * p[2] + draw.model[13];
    };
    for (const auto& draw : part->draws) {
        if (!draw.mesh->wind.empty() || draw.material->alpha_mode == StaticAlphaMode::Blend)
            return part;
        for (const auto& vertex : draw.mesh->vertices) {
            bottom = std::min(bottom, height(draw, vertex));
            top = std::max(top, height(draw, vertex));
        }
    }
    if (!(top > bottom))
        return part;
    // The trunk term moves a full weight by 6 cm. See windSway() in static_asset.vert.
    const double tip = std::min(1.0, (top - bottom) * 0.04 / 0.06);
    auto result = std::make_shared<StaticDrawSnapshot>(*part);
    for (std::size_t i = 0; i < result->draws.size(); ++i) {
        auto& draw = result->draws[i];
        auto mesh = std::make_shared<StaticMesh>(*draw.mesh);
        mesh->identity += ":plant-wind:" + std::to_string(i);
        mesh->wind.reserve(mesh->vertices.size());
        for (const auto& vertex : mesh->vertices) {
            const double t = (height(draw, vertex) - bottom) / (top - bottom);
            const auto weight = [&](double full) {
                return static_cast<std::uint8_t>(std::lround(255 * full * tip * t * t));
            };
            mesh->wind.push_back({weight(1), weight(0.5), weight(0.5), 0});
        }
        draw.mesh = std::move(mesh);
    }
    return result;
}

std::shared_ptr<const KitModel>
KitModel::Make(std::string part,
               std::vector<std::shared_ptr<const StaticDrawSnapshot>> levels,
               std::vector<float> deviation,
               bool hero,
               PropVariationRanges variation) {
    if (levels.empty() || levels.size() > kStaticPropLodCount || deviation.size() != levels.size())
        throw std::invalid_argument("invalid LOD chain for kit part " + part);
    auto model = std::make_shared<KitModel>();
    double low = std::numeric_limits<double>::max();
    double high = std::numeric_limits<double>::lowest();
    for (auto& draws : levels) {
        if (!draws || draws->draws.empty())
            throw std::invalid_argument("kit part has a LOD without geometry: " + part);
        if (model->levels.empty()) {
            for (const auto& draw : draws->draws) {
                low = std::min(low, draw.world_bounds.minimum[1]);
                high = std::max(high, draw.world_bounds.maximum[1]);
            }
        }
        const auto triangles = Triangles(*draws);
        model->levels.push_back({std::move(draws), triangles});
    }
    model->part = std::move(part);
    model->deviation = std::move(deviation);
    model->hero = hero;
    model->variation = variation;
    model->bottom = low;
    model->height = high - low;
    return model;
}

void WorldKitDraws::SetSites(KitChannel channel, KitReach reach, std::vector<KitSite> sites) {
    Channel next{reach, {}};
    const auto old = m_channels.find(channel);
    for (auto& site : sites) {
        if (!site.model || !(site.scale > 0) || !std::isfinite(site.scale))
            throw std::invalid_argument("invalid kit site");
        const auto id = site.id;
        Entry entry{std::move(site)};
        if (old != m_channels.end()) {
            const auto kept = old->second.entries.find(id);
            if (kept != old->second.entries.end() && kept->second.site.model == entry.site.model &&
                kept->second.site.ground == entry.site.ground &&
                kept->second.site.sink == entry.site.sink &&
                kept->second.site.yaw == entry.site.yaw &&
                kept->second.site.scale == entry.site.scale)
                entry = std::move(kept->second);
        }
        if (!next.entries.emplace(id, std::move(entry)).second)
            throw std::invalid_argument("duplicate kit site id");
    }
    if (next.entries.empty())
        m_channels.erase(channel);
    else
        m_channels.insert_or_assign(channel, std::move(next));
    m_dirty = true;
}

void WorldKitDraws::Clear() {
    m_channels.clear();
    m_snapshot.reset();
    m_eye.reset();
    m_stats = {};
    m_dirty = false;
}

std::shared_ptr<const StaticDrawSnapshot> WorldKitDraws::Select(const LodView& view,
                                                                const glm::dvec3& eye) {
    if (m_channels.empty()) {
        Clear();
        return {};
    }
    if (!m_dirty && m_eye && SameView(view, m_view) && glm::distance(*m_eye, eye) < kMoveMetres)
        return m_snapshot;
    m_eye = eye;
    m_view = view;
    m_dirty = false;

    struct Chosen {
        double distance;
        KitChannel channel;
        Entry* entry;
        int level;
        bool demoted = false;
    };
    std::vector<Chosen> chosen;
    for (auto& [kind, channel] : m_channels) {
        std::vector<Chosen> nearest;
        for (auto& [id, entry] : channel.entries) {
            const double distance = glm::distance(entry.site.ground, eye);
            if (distance <= channel.reach.distance) {
                nearest.push_back({distance, kind, &entry, 0});
            } else {
                entry.history = -1;
                entry.level = -1;
                entry.placed.reset();
            }
        }
        // The map order breaks ties, so the result does not depend on insertion order.
        std::stable_sort(nearest.begin(), nearest.end(), [](const auto& a, const auto& b) {
            return a.distance < b.distance;
        });
        for (std::size_t i = channel.reach.count; i < nearest.size(); ++i)
            nearest[i].entry->placed.reset();
        nearest.resize(std::min(nearest.size(), channel.reach.count));
        chosen.insert(chosen.end(), nearest.begin(), nearest.end());
    }
    std::stable_sort(chosen.begin(), chosen.end(), [](const auto& a, const auto& b) {
        return a.distance < b.distance;
    });

    m_stats = {};
    std::size_t draws = 0;
    std::size_t kept = 0;
    for (auto& item : chosen) {
        const auto& site = item.entry->site;
        const auto& model = *site.model;
        const int last = static_cast<int>(model.levels.size()) - 1;
        const auto distance = static_cast<float>(item.distance);
        const auto choice = SelectMeshLod(view,
                                          distance,
                                          static_cast<float>(site.scale),
                                          model.deviation,
                                          std::min(SelectStaticPropLod(distance), last),
                                          item.entry->history,
                                          false,
                                          model.hero);
        item.entry->history = choice.history;
        item.level = std::clamp(choice.level, 0, last);
        const auto count = model.levels[static_cast<std::size_t>(item.level)].draws->draws.size();
        if (draws + count > kMaxDraws)
            break;
        draws += count;
        m_stats.triangles += model.levels[static_cast<std::size_t>(item.level)].triangles;
        ++kept;
    }
    chosen.resize(kept);
    // Spend the triangle budget on the nearest sites. Each round takes one level from the
    // farthest sites first, so nothing falls to its last level while a finer one still fits.
    const auto budget = kMaxTrianglesPerVisibleInstance * kept;
    for (bool lowered = true; lowered && m_stats.triangles > budget;) {
        lowered = false;
        for (auto it = chosen.rbegin(); it != chosen.rend() && m_stats.triangles > budget; ++it) {
            const auto& levels = it->entry->site.model->levels;
            if (it->level + 1 >= static_cast<int>(levels.size()))
                continue;
            m_stats.triangles -= levels[static_cast<std::size_t>(it->level)].triangles;
            ++it->level;
            m_stats.triangles += levels[static_cast<std::size_t>(it->level)].triangles;
            m_stats.demoted += it->demoted ? 0U : 1U;
            it->demoted = lowered = true;
        }
    }

    bool changed = !m_snapshot;
    auto next = std::make_shared<StaticDrawSnapshot>();
    next->revision = m_revision + 1;
    for (const auto& item : chosen) {
        auto& entry = *item.entry;
        if (!entry.placed || entry.level != item.level) {
            entry.placed = PlaceStaticDraws(
                *entry.site.model->levels[static_cast<std::size_t>(item.level)].draws,
                InstanceId(item.channel, entry.site.id),
                Placement(entry.site),
                1,
                {entry.site.model->variation, entry.site.id});
            entry.level = item.level;
        }
        next->draws.insert(
            next->draws.end(), entry.placed->draws.begin(), entry.placed->draws.end());
    }
    m_stats.sites = kept;
    m_stats.draws = next->draws.size();
    if (!changed && m_snapshot->draws.size() == next->draws.size()) {
        for (std::size_t i = 0; i < next->draws.size() && !changed; ++i) {
            const auto& a = m_snapshot->draws[i];
            const auto& b = next->draws[i];
            changed = a.key != b.key || a.mesh != b.mesh || a.model != b.model;
        }
        if (!changed)
            return m_snapshot;
    }
    ++m_revision;
    m_snapshot = next->draws.empty() ? nullptr : std::move(next);
    return m_snapshot;
}

} // namespace Luminumbra::Rendering
