#include "WorldScatterStreamer.h"

#include "luminumbra_common/components/CoreComponents.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

namespace Luminumbra::Client {

namespace {

constexpr std::array kLayers{
    ScatterLayer::Tree, ScatterLayer::Rock, ScatterLayer::Bush, ScatterLayer::Dressing};

bool Finished(const JobHandle& handle) {
    return !handle.counter || handle.counter->load(std::memory_order_acquire) <= 0;
}

// Most cells that can be resident at once, wherever the player stands in a cell. It counts at
// points 4 m apart, with a reach that also covers every place between them.
std::size_t MostResidentCells(float reach_m) {
    constexpr int kStep = 4;
    const double cell = kScatterCellSize;
    const double reach = reach_m + kStep * std::numbers::sqrt2 / 2.0;
    const int around = static_cast<int>(reach / cell) + 1;
    int most = 0;
    for (int x = 0; x <= static_cast<int>(cell); x += kStep) {
        for (int z = 0; z <= static_cast<int>(cell); z += kStep) {
            int count = 0;
            for (int row = -around; row <= around; ++row) {
                const double off = std::max({row * cell - x, x - (row + 1) * cell, 0.0});
                if (off > reach)
                    continue;
                const double half = std::sqrt(reach * reach - off * off);
                count += static_cast<int>(std::floor((z + half) / cell)) -
                         static_cast<int>(std::ceil((z - half) / cell)) + 2;
            }
            most = std::max(most, count);
        }
    }
    return static_cast<std::size_t>(most);
}

// Most entities the resident cells of one layer can need.
std::size_t LayerEntities(const WorldScatter& scatter, ScatterLayer layer) {
    const auto& rule = ScatterRule(layer);
    return MostResidentCells(rule.reach_m + WorldScatterStreamer::kUnloadMargin) *
           static_cast<std::size_t>(rule.max_per_cell) * scatter.meshes_per_placement(layer);
}

} // namespace

WorldScatterStreamer::WorldScatterStreamer(JobSystem& jobs,
                                           entt::registry& registry,
                                           std::shared_ptr<const WorldScatter> scatter,
                                           ScatterRockStandIns rocks)
    : m_jobs(jobs)
    , m_registry(registry)
    , m_scatter(std::move(scatter))
    , m_rocks(std::move(rocks)) {
    for (const auto layer : kLayers)
        m_pool_size += LayerEntities(*m_scatter, layer);
    m_free.resize(m_pool_size);
    m_registry.create(m_free.begin(), m_free.end());
}

WorldScatterStreamer::~WorldScatterStreamer() {
    wait_for_jobs();
}

void WorldScatterStreamer::wait_for_jobs() {
    for (const auto& handle : m_abandoned)
        m_jobs.wait(handle);
    m_abandoned.clear();
    for (auto& [cell, unit] : m_units) {
        if (unit.job.counter)
            m_jobs.wait(unit.job);
    }
}

void WorldScatterStreamer::replace(std::shared_ptr<const WorldScatter> scatter) {
    wait_for_jobs();
    for (auto& [cell, unit] : m_units)
        unit.state = Unit::State::Unloading;
    unload(std::numeric_limits<std::size_t>::max());
    m_scatter = std::move(scatter);
}

void WorldScatterStreamer::retire_far_cells(glm::vec2 focus) {
    for (auto it = m_units.begin(); it != m_units.end();) {
        auto& [cell, unit] = *it;
        unit.distance = ScatterCellDistance(cell, focus);
        if (unit.distance <= ScatterRule(cell.layer).reach_m + kUnloadMargin) {
            ++it;
            continue;
        }
        if (!Finished(unit.job))
            m_abandoned.push_back(unit.job);
        if (unit.empty()) {
            it = m_units.erase(it);
            continue;
        }
        unit.state = Unit::State::Unloading;
        ++it;
    }
}

void WorldScatterStreamer::request_cells(glm::vec2 focus, bool complete) {
    std::vector<std::pair<float, ScatterCell>> missing;
    for (const auto layer : kLayers) {
        if (m_scatter->meshes_per_placement(layer) == 0)
            continue;
        for (const auto& cell : ScatterCellsInReach(layer, focus, ScatterRule(layer).reach_m)) {
            if (!m_units.contains(cell))
                missing.emplace_back(ScatterCellDistance(cell, focus), cell);
        }
    }
    std::ranges::sort(missing);

    std::size_t running = m_abandoned.size();
    for (const auto& [cell, unit] : m_units)
        running += unit.state == Unit::State::Computing ? 1 : 0;
    const std::size_t limit = complete ? std::numeric_limits<std::size_t>::max()
                              : missing.size() > kBacklogCells ? kBacklogMaxJobs
                                                               : kMaxJobs;
    std::size_t started = 0;
    for (; started < missing.size() && running < limit; ++started, ++running) {
        const auto& [distance, cell] = missing[started];
        Unit unit;
        unit.distance = distance;
        unit.placements = std::make_shared<std::vector<ScatterPlacement>>();
        unit.job =
            m_jobs.dispatch_batch({[scatter = m_scatter, out = unit.placements, target = cell] {
                *out = scatter->cell(target);
            }});
        m_units.emplace(cell, std::move(unit));
    }
    m_waiting = missing.size() - started;
}

void WorldScatterStreamer::collect_jobs(bool complete) {
    std::erase_if(m_abandoned, Finished);
    for (auto& [cell, unit] : m_units) {
        if (unit.state != Unit::State::Computing)
            continue;
        if (complete)
            m_jobs.wait(unit.job);
        if (!Finished(unit.job))
            continue;
        unit.job = {};
        unit.state = unit.placements->empty() ? Unit::State::Resident : Unit::State::Loading;
    }
}

std::size_t WorldScatterStreamer::unload(std::size_t budget) {
    std::size_t changed = 0;
    for (auto it = m_units.begin(); it != m_units.end() && changed < budget;) {
        auto& unit = it->second;
        if (unit.state != Unit::State::Unloading) {
            ++it;
            continue;
        }
        while (!unit.entities.empty() && changed < budget) {
            const auto entity = unit.entities.back();
            unit.entities.pop_back();
            m_registry.remove<Components::StaticMeshComponent, Components::TransformComponent>(
                entity);
            m_free.push_back(entity);
            ++changed;
        }
        while (!unit.stand_ins.empty() && changed < budget) {
            m_rocks.remove(unit.stand_ins.back());
            unit.stand_ins.pop_back();
            ++changed;
        }
        it = unit.empty() ? m_units.erase(it) : std::next(it);
    }
    return changed;
}

std::size_t WorldScatterStreamer::load(std::size_t budget) {
    std::vector<std::pair<float, ScatterCell>> ready;
    for (const auto& [cell, unit] : m_units) {
        if (unit.state == Unit::State::Loading)
            ready.emplace_back(unit.distance, cell);
    }
    std::ranges::sort(ready);
    std::size_t changed = 0;
    for (const auto& [distance, cell] : ready) {
        auto& unit = m_units.at(cell);
        while (unit.next < unit.placements->size()) {
            const auto& placement = (*unit.placements)[unit.next];
            if (changed >= budget)
                return changed;
            if (cell.layer == ScatterLayer::Rock && m_rocks.place) {
                const auto& surface = placement.surface;
                if (m_rocks.place(surface)) {
                    unit.stand_ins.push_back(surface);
                    ++changed;
                    ++unit.next;
                    continue;
                }
            }
            const auto& meshes = m_scatter->parts()[placement.part].meshes;
            // A part never loads by halves; what does not fit waits for the next frame.
            if (meshes.size() > budget - changed || meshes.size() > m_free.size())
                return changed;
            for (const auto& mesh : meshes) {
                const auto entity = m_free.back();
                m_free.pop_back();
                m_registry.emplace<Components::TransformComponent>(
                    entity,
                    Components::TransformComponent{.position = placement.position,
                                                   .rotation = placement.rotation,
                                                   .scale = placement.scale});
                m_registry.emplace<Components::StaticMeshComponent>(
                    entity,
                    Components::StaticMeshComponent{.meshPath = mesh.key,
                                                    .materialId = mesh.material});
                unit.entities.push_back(entity);
            }
            changed += meshes.size();
            ++unit.next;
        }
        unit.state = Unit::State::Resident;
    }
    return changed;
}

void WorldScatterStreamer::update(glm::vec2 focus, bool complete) {
    constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();
    retire_far_cells(focus);
    if (complete)
        unload(kUnlimited); // before the requests, so a cell caught mid-unload reloads
    request_cells(focus, complete);
    collect_jobs(complete);
    std::size_t budget = kUnlimited;
    if (!complete) {
        const auto cells = stats().pending_cells;
        budget = cells > kBacklogCells ? kBacklogEntityBudget : kEntityBudget;
        budget -= std::min(budget, unload(budget));
    }
    if (budget > 0)
        load(budget);
}

WorldScatterStreamer::Stats WorldScatterStreamer::stats() const {
    Stats stats;
    stats.pending_cells = m_waiting;
    stats.pool_entities = m_pool_size;
    stats.live_entities = m_pool_size - m_free.size();
    stats.jobs = m_abandoned.size();
    for (const auto& [cell, unit] : m_units) {
        switch (unit.state) {
            case Unit::State::Computing:
                ++stats.jobs;
                ++stats.pending_cells;
                break;
            case Unit::State::Loading:
                ++stats.pending_cells;
                break;
            case Unit::State::Resident:
                ++stats.resident_cells;
                stats.placements.at(static_cast<std::size_t>(cell.layer)) +=
                    unit.placements->size();
                break;
            case Unit::State::Unloading:
                break;
        }
    }
    return stats;
}

} // namespace Luminumbra::Client
