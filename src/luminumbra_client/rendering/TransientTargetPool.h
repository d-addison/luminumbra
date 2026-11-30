#pragma once

// Transient render-target planning for the frame graph. Pure CPU logic over resource NAME strings
// and plain descriptors: no GL, no sim, no readback, so it can never feed world_hash.
//
// On OpenGL, "aliasing" means a pool of same-shape attachments reused across non-overlapping
// lifetimes (true memory aliasing comes with the explicit-API port). This header derives each
// target's lifetime from the frame graph's declared reads and writes plus the scheduled pass order,
// then hands same-shape targets with disjoint lifetimes the same backing slot.
//
// LIFETIME. A target is live from the first scheduled pass that touches it to the last one, both
// ends inclusive. Two targets may share a slot only when one's last pass is strictly before the
// other's first pass, so a pass that reads one target while writing the other never aliases them.
// The lifetime is derived over the whole static schedule, not one frame's pruned plan, so a pass
// that is pruned or idle in some frame never lets two targets collide in another.
//
// NEVER POOLED. A target that is declared as history (TAAU history, froxel reprojection), a target
// whose first scheduled access is a read (its contents come from the previous frame), and a target
// no scheduled pass touches all stay permanent. A pooled target is only ever valid inside the
// frame that wrote it.

#include "RenderGraph.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

// Everything that must match for two targets to be backed by one GL object.
struct TransientTargetShape {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0; // nonzero selects a 3D volume
    std::uint32_t layers = 1;
    std::uint32_t internal_format = 0; // raw GL enum
    std::uint32_t min_filter = 0;      // raw GL enums; sampler state lives on the texture object
    std::uint32_t mag_filter = 0;
    std::uint32_t wrap_s = 0;
    std::uint32_t wrap_t = 0;
    std::uint32_t wrap_r = 0;

    bool operator==(const TransientTargetShape&) const = default;
};

struct TransientTargetDesc {
    std::string resource; // the frame graph resource name, for example "ssao.raw"
    TransientTargetShape shape;
    std::size_t bytes = 0; // logical storage of one backing object of this shape
    bool history = false;  // read in a later frame: never pooled
};

// The scheduled span of one target. first/last are positions in the schedule, -1 when no scheduled
// pass touches the target.
struct TransientLifetime {
    std::string resource;
    int first = -1;
    int last = -1;
    // The first pass to touch the target reads it, so its contents come from an earlier frame.
    bool read_before_write = false;
    bool touched() const {
        return first >= 0;
    }
};

// Lifetimes of `resources` over `order`, a schedule previously returned by graph.schedule().
inline std::vector<TransientLifetime>
DeriveTransientLifetimes(const RenderGraph& graph,
                         const std::vector<std::string>& order,
                         const std::vector<std::string>& resources) {
    auto listed = [](const std::vector<std::string>& list, const std::string& name) {
        return std::find(list.begin(), list.end(), name) != list.end();
    };
    std::vector<TransientLifetime> lifetimes;
    lifetimes.reserve(resources.size());
    for (const std::string& resource : resources) {
        TransientLifetime lifetime;
        lifetime.resource = resource;
        for (std::size_t k = 0; k < order.size(); ++k) {
            const RenderGraphNode* node = nullptr;
            for (const RenderGraphNode& candidate : graph.nodes()) {
                if (candidate.name == order[k]) {
                    node = &candidate;
                    break;
                }
            }
            if (node == nullptr)
                continue;
            const bool reads =
                listed(node->reads, resource) || listed(node->latest_writer_reads, resource);
            const bool writes = listed(node->writes, resource);
            if (!reads && !writes)
                continue;
            if (!lifetime.touched()) {
                lifetime.first = static_cast<int>(k);
                lifetime.read_before_write = reads;
            }
            lifetime.last = static_cast<int>(k);
        }
        lifetimes.push_back(std::move(lifetime));
    }
    return lifetimes;
}

// One backing object and the targets that take turns using it, in schedule order.
struct TransientSlot {
    TransientTargetShape shape;
    std::size_t bytes = 0;
    std::vector<std::string> members;
    int last = -1; // the last scheduled pass of the latest member
};

struct TransientPoolStats {
    std::size_t pooled_targets = 0;    // targets that share a backing object with another target
    std::size_t permanent_targets = 0; // every other target the plan was asked about
    std::size_t backing_objects = 0;   // objects behind the pooled targets
    std::size_t pooled_bytes = 0;      // storage of those objects
    std::size_t saved_bytes = 0;       // storage the pooled targets would need without sharing
    std::size_t high_water_pooled_bytes = 0; // largest pooled_bytes seen (see TransientPoolTracker)
};

struct TransientTargetPlan {
    std::vector<TransientSlot> slots;
    std::vector<std::string> permanent; // targets that keep their own storage, in input order

    // The slot index of `resource`, or -1 when it is not in any slot.
    int slot_of(const std::string& resource) const {
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (std::find(slots[i].members.begin(), slots[i].members.end(), resource) !=
                slots[i].members.end()) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    // The target whose storage `resource` reuses, or "" when it owns its storage (it is the first
    // member of its slot, permanent, or unknown).
    std::string donor_of(const std::string& resource) const {
        const int slot = slot_of(resource);
        if (slot < 0)
            return {};
        const std::vector<std::string>& members = slots[static_cast<std::size_t>(slot)].members;
        return members.front() == resource ? std::string() : members.front();
    }
    bool shares_storage(const std::string& resource) const {
        const int slot = slot_of(resource);
        return slot >= 0 && slots[static_cast<std::size_t>(slot)].members.size() > 1;
    }

    TransientPoolStats stats() const {
        TransientPoolStats result;
        for (const TransientSlot& slot : slots) {
            if (slot.members.size() > 1) {
                result.pooled_targets += slot.members.size();
                ++result.backing_objects;
                result.pooled_bytes += slot.bytes;
                result.saved_bytes += slot.bytes * (slot.members.size() - 1);
            } else {
                ++result.permanent_targets;
            }
        }
        result.permanent_targets += permanent.size();
        result.high_water_pooled_bytes = result.pooled_bytes;
        return result;
    }

    // One line for logs: "pooled 2 / permanent 4, 1 shared object, 4 MiB saved".
    std::string describe() const {
        const TransientPoolStats s = stats();
        return "pooled " + std::to_string(s.pooled_targets) + " / permanent " +
               std::to_string(s.permanent_targets) + ", " + std::to_string(s.backing_objects) +
               " shared object(s), " + std::to_string(s.saved_bytes) + " bytes saved";
    }
};

// Assign backing slots. Eligible targets are taken in order of first use; each joins the first slot
// of equal shape whose latest member ends strictly before it begins, or opens a new slot.
inline TransientTargetPlan PlanTransientTargets(const RenderGraph& graph,
                                                const std::vector<std::string>& order,
                                                const std::vector<TransientTargetDesc>& targets) {
    std::vector<std::string> names;
    names.reserve(targets.size());
    for (const TransientTargetDesc& target : targets)
        names.push_back(target.resource);
    const std::vector<TransientLifetime> lifetimes = DeriveTransientLifetimes(graph, order, names);

    TransientTargetPlan plan;
    std::vector<std::size_t> eligible;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const TransientLifetime& lifetime = lifetimes[i];
        if (targets[i].history || !lifetime.touched() || lifetime.read_before_write) {
            plan.permanent.push_back(targets[i].resource);
        } else {
            eligible.push_back(i);
        }
    }
    std::stable_sort(eligible.begin(), eligible.end(), [&](std::size_t a, std::size_t b) {
        return lifetimes[a].first < lifetimes[b].first;
    });
    for (const std::size_t i : eligible) {
        const TransientLifetime& lifetime = lifetimes[i];
        TransientSlot* home = nullptr;
        for (TransientSlot& slot : plan.slots) {
            if (slot.shape == targets[i].shape && slot.last < lifetime.first) {
                home = &slot;
                break;
            }
        }
        if (home == nullptr) {
            plan.slots.push_back({});
            home = &plan.slots.back();
            home->shape = targets[i].shape;
            home->bytes = targets[i].bytes;
        }
        home->members.push_back(targets[i].resource);
        home->last = lifetime.last;
    }
    return plan;
}

// Keeps the high-water mark of pooled bytes across replans (a resize replans at the new extent).
class TransientPoolTracker {
public:
    void record(const TransientTargetPlan& plan) {
        m_stats = plan.stats();
        m_high_water = std::max(m_high_water, m_stats.pooled_bytes);
        m_stats.high_water_pooled_bytes = m_high_water;
    }
    const TransientPoolStats& stats() const {
        return m_stats;
    }

private:
    TransientPoolStats m_stats;
    std::size_t m_high_water = 0;
};

} // namespace Luminumbra::Rendering
