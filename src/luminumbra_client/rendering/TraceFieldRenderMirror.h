#pragma once

#include "luminumbra_common/fields/SimulatedTraceField.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <glm/glm.hpp>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// One metre cells in a bounded, direct-mapped cache. The tile tags are exact
// half-precision integers in the supported range, including on the negative side of zero.
// A distant replacement can evict a trace but cannot repeat it across the world.
class TraceFieldRenderMirror {
public:
    static constexpr int extent = 512;
    static constexpr std::size_t dirty_budget = 256;
    static constexpr std::uint64_t regrowth_ticks = 900;
    static constexpr unsigned path_mask = 7;
    static constexpr unsigned path_worn = 4;
    static constexpr unsigned scorch = 8;
    static constexpr unsigned spill = 16;

    struct Update {
        int index;
        // RGBA16F = tile X, tile Z, channel bits, ground height.
        glm::vec4 texel;
    };

    // An old road lies under whatever comes later: a bound field covers it only where it has
    // traces.
    void seed_road(glm::vec3 at) {
        if (!valid(at))
            return;
        roads_[address(at)] = {tile(at), at.y};
        if (simulated_ != nullptr)
            simulated_dirty_ = true;
        else
            stamp(at, path_worn, 0);
    }
    void step(glm::vec3 at) {
        stamp(at, 1, 0);
    }
    void burn(glm::vec3 at, std::uint64_t tick) {
        stamp(at, scorch, tick);
    }
    void stain(glm::vec3 at) {
        stamp(at, spill, 0);
    }

    // Bind a server-authoritative or replicated SimulatedTraceField. While non-null,
    // publish(tick) mirrors its cells under the same dirty_budget instead of local stamps.
    // Pass nullptr to restore render-only fallback.
    void bind_simulated(const world::SimulatedTraceField* field) {
        if (simulated_ == field) {
            return;
        }
        const bool was_simulated = simulated_ != nullptr;
        simulated_ = field;
        simulated_dirty_ = field != nullptr;
        synced_generation_ = 0;
        next_simulated_expiry_ = std::numeric_limits<std::uint64_t>::max();
        if (simulated_ != nullptr) {
            expirations_.clear();
        } else if (was_simulated) {
            std::vector<int> stale_indices;
            for (const auto& [index, cell] : cells_) {
                if (cell.flags != 0) {
                    stale_indices.push_back(index);
                }
            }
            std::sort(stale_indices.begin(), stale_indices.end());
            for (const int index : stale_indices) {
                uncover(index);
            }
            for (const auto& [index, road] : roads_) {
                uncover(index);
            }
        }
    }
    [[nodiscard]] const world::SimulatedTraceField* simulated_source() const noexcept {
        return simulated_;
    }

    // Publish once per frame. Repeated stamps coalesce before admission.
    // The CPU fallback sees only the same cells as the two GPU consumers.
    void publish(std::uint64_t tick) {
        updates_.clear();
        if (simulated_ != nullptr) {
            sync_simulated(tick);
        }
        std::size_t remaining = dirty_budget;
        while (!expirations_.empty() && expirations_.begin()->first <= tick && remaining) {
            --remaining;
            const int index = expirations_.begin()->second;
            expirations_.erase(expirations_.begin());
            auto& cell = cells_.at(index);
            cell.expires = 0;
            cell.flags &= ~scorch;
            if (!cell.queued)
                commit(index, cell);
        }
        while (!pending_.empty() && remaining) {
            --remaining;
            const int index = pending_.front();
            pending_.pop_front();
            auto& cell = cells_.at(index);
            cell.queued = false;
            commit(index, cell);
        }
    }

    std::span<const Update> updates() const {
        return updates_;
    }
    bool active() const {
        return active_cells_ != 0;
    }

    unsigned sample(glm::vec3 at) const {
        if (!valid(at))
            return 0;
        const auto it = cells_.find(address(at));
        if (it == cells_.end())
            return 0;
        const auto& pixel = it->second.visible;
        if (glm::vec2(pixel) != tile(at) || std::abs(pixel.w - at.y) > 1.5f)
            return 0;
        return static_cast<unsigned>(pixel.z);
    }

    // Match grass_scatter.comp. A stable per-anchor threshold thins both
    // paths monotonically without modifying the cached candidate distribution.
    float grass_scale(glm::vec3 at) const {
        const unsigned flags = sample(at);
        if (flags & scorch)
            return 0;
        const unsigned wear = flags & path_mask;
        if (!wear)
            return 1;
        auto hash = std::bit_cast<std::uint32_t>(at.x) * 0x9e3779b9u;
        hash ^= std::bit_cast<std::uint32_t>(at.z) * 0x85ebca6bu;
        if ((hash >> 28) < 3 * wear)
            return 0;
        return 1.f - static_cast<float>(wear) * .1875f;
    }

private:
    struct Cell {
        glm::vec4 visible{0};
        glm::vec2 tag{0};
        float height = 0;
        unsigned flags = 0;
        std::uint64_t expires = 0;
        bool queued = false;
    };

    static bool valid(glm::vec3 at) {
        return std::abs(at.x) < extent * 2048.f && std::abs(at.z) < extent * 2048.f &&
               std::abs(at.y) <= 65504.f;
    }
    static glm::vec2 tile(glm::vec3 at) {
        return glm::floor(glm::vec2(at.x, at.z) / static_cast<float>(extent));
    }
    static int address(glm::vec3 at) {
        const auto slot = [](float coordinate) {
            return static_cast<int>(std::floor(coordinate)) & (extent - 1);
        };
        return slot(at.z) * extent + slot(at.x);
    }
    void stamp(glm::vec3 at, unsigned channel, std::uint64_t tick) {
        if (!valid(at))
            return;
        const int index = address(at);
        auto& cell = cells_[index];
        const bool replace = cell.tag != tile(at) || std::abs(cell.height - at.y) > 1.5f;
        if (cell.expires && (replace || channel == scorch)) {
            expirations_.erase({cell.expires, index});
            cell.expires = 0;
        }
        if (replace)
            cell.flags = 0;
        if (!cell.flags) {
            cell.tag = tile(at);
            cell.height = at.y;
        }
        const auto before = cell.flags;
        if (channel == scorch) {
            cell.expires = tick + regrowth_ticks;
            expirations_.emplace(cell.expires, index);
        }
        if (channel <= 4) {
            const auto wear = std::min(4u, (cell.flags & path_mask) + channel);
            cell.flags = (cell.flags & ~path_mask) | wear;
        } else {
            cell.flags |= channel;
        }
        if (cell.flags != before && !cell.queued) {
            pending_.push_back(index);
            cell.queued = true;
        }
    }
    void commit(int index, Cell& cell) {
        const glm::vec4 next(cell.tag, static_cast<float>(cell.flags), cell.height);
        if (cell.visible != next) {
            if (cell.visible.z != 0)
                --active_cells_;
            if (cell.flags)
                ++active_cells_;
            cell.visible = next;
            updates_.push_back({index, next});
        }
        if (!cell.flags)
            cells_.erase(index);
    }

    struct Road {
        glm::vec2 tag{0};
        float height = 0.0f;
    };

    struct DesiredCell {
        glm::vec2 tag{0};
        float height = 0.0f;
        unsigned flags = 0;
        std::uint64_t stamp_tick = 0;
        world::TraceCellKey key{};
    };

    void show(int index, const DesiredCell& want) {
        shown_[index] = want.key;
        unsigned flags = want.flags;
        const auto road = roads_.find(index);
        if (road != roads_.end() && road->second.tag == want.tag &&
            std::abs(road->second.height - want.height) <= 1.5f) {
            flags = (flags & ~path_mask) | path_worn;
        }
        put(index, want.tag, want.height, flags);
    }

    // The simulated trace of a pixel is gone: back to the old road, or to bare ground.
    void uncover(int index) {
        if (const auto road = roads_.find(index); road != roads_.end()) {
            put(index, road->second.tag, road->second.height, path_worn);
        } else if (const auto cell = cells_.find(index); cell != cells_.end()) {
            put(index, cell->second.tag, cell->second.height, 0);
        }
    }

    void put(int index, glm::vec2 tag, float height, unsigned flags) {
        auto& cell = cells_[index];
        cell.expires = 0;
        if (cell.tag == tag && cell.height == height && cell.flags == flags) {
            return;
        }
        cell.tag = tag;
        cell.height = height;
        cell.flags = flags;
        if (!cell.queued) {
            pending_.push_back(index);
            cell.queued = true;
        }
    }

    // One changed cell. Where two cells of the world share a pixel, the newer one shows; when
    // that one goes, the other returns with its next change or the next full pass.
    void sync_cell(world::TraceCellKey key, std::uint64_t tick) {
        const auto* sim_cell = simulated_->find_cell(key);
        unsigned active_flags = sim_cell ? sim_cell->flags : 0u;
        if ((active_flags & scorch) != 0) {
            if (sim_cell->burn_expiry_tick <= tick) {
                active_flags &= ~scorch;
            } else {
                next_simulated_expiry_ =
                    std::min(next_simulated_expiry_, sim_cell->burn_expiry_tick);
            }
        }
        const glm::vec3 pos(static_cast<float>(key.x) + 0.5f,
                            sim_cell ? static_cast<float>(sim_cell->height_mm) * 0.001f : 0.0f,
                            static_cast<float>(key.z) + 0.5f);
        if (!valid(pos)) {
            return;
        }
        const int index = address(pos);
        const auto now = shown_.find(index);
        const bool shows_other = now != shown_.end() && now->second != key;
        if (active_flags == 0) {
            if (now == shown_.end() || shows_other) {
                return;
            }
            shown_.erase(now);
            uncover(index);
            return;
        }
        if (shows_other) {
            const auto* other = simulated_->find_cell(now->second);
            if (other &&
                (other->last_stamp_tick > sim_cell->last_stamp_tick ||
                 (other->last_stamp_tick == sim_cell->last_stamp_tick && key < now->second))) {
                return;
            }
        }
        show(index,
             {.tag = tile(pos),
              .height = pos.y,
              .flags = active_flags,
              .stamp_tick = sim_cell->last_stamp_tick,
              .key = key});
    }

    void sync_simulated(std::uint64_t tick) {
        if (!simulated_) {
            return;
        }
        const std::uint64_t current_gen = simulated_->generation();
        if (!simulated_dirty_ && current_gen == synced_generation_ &&
            tick < next_simulated_expiry_) {
            return;
        }
        // Walkers change a few cells per tick in a field of many thousands.
        if (!simulated_dirty_ && tick < next_simulated_expiry_) {
            if (const auto changes = simulated_->changes_since(synced_generation_)) {
                for (const auto& key : *changes) {
                    sync_cell(key, tick);
                }
                synced_generation_ = current_gen;
                return;
            }
        }
        next_simulated_expiry_ = std::numeric_limits<std::uint64_t>::max();
        shown_.clear();
        std::map<int, DesiredCell> desired;
        for (const auto& [key, sim_cell] : simulated_->cells()) {
            unsigned active_flags = sim_cell.flags;
            if ((active_flags & scorch) != 0) {
                if (sim_cell.burn_expiry_tick <= tick) {
                    active_flags &= ~scorch;
                } else {
                    next_simulated_expiry_ =
                        std::min(next_simulated_expiry_, sim_cell.burn_expiry_tick);
                }
            }
            if (active_flags == 0) {
                continue;
            }
            const glm::vec3 pos(static_cast<float>(key.x) + 0.5f,
                                static_cast<float>(sim_cell.height_mm) * 0.001f,
                                static_cast<float>(key.z) + 0.5f);
            if (!valid(pos)) {
                continue;
            }
            const int index = address(pos);
            DesiredCell candidate{
                .tag = tile(pos),
                .height = pos.y,
                .flags = active_flags,
                .stamp_tick = sim_cell.last_stamp_tick,
                .key = key,
            };
            const auto existing = desired.find(index);
            if (existing == desired.end() || candidate.stamp_tick > existing->second.stamp_tick ||
                (candidate.stamp_tick == existing->second.stamp_tick &&
                 existing->second.key < candidate.key)) {
                desired[index] = candidate;
            }
        }

        std::vector<int> stale_indices;
        for (const auto& [index, cell] : cells_) {
            if (!desired.contains(index) && cell.flags != 0) {
                stale_indices.push_back(index);
            }
        }
        std::sort(stale_indices.begin(), stale_indices.end());
        for (const int index : stale_indices) {
            uncover(index);
        }
        for (const auto& [index, road] : roads_) {
            if (!desired.contains(index)) {
                uncover(index);
            }
        }
        for (const auto& [index, want] : desired) {
            show(index, want);
        }
        synced_generation_ = current_gen;
        simulated_dirty_ = false;
    }

    std::unordered_map<int, Cell> cells_;
    std::unordered_map<int, world::TraceCellKey> shown_; // the simulated cell behind each pixel
    std::map<int, Road> roads_;                          // drawn by this client only
    std::deque<int> pending_;
    std::set<std::pair<std::uint64_t, int>> expirations_;
    std::vector<Update> updates_;
    std::size_t active_cells_ = 0;
    const world::SimulatedTraceField* simulated_ = nullptr;
    std::uint64_t synced_generation_ = 0;
    std::uint64_t next_simulated_expiry_ = std::numeric_limits<std::uint64_t>::max();
    bool simulated_dirty_ = false;
};

} // namespace Luminumbra::Rendering
