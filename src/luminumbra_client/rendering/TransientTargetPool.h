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
// A change in live schedule, external reads or descriptor generation requires a new plan
// before offering a donor to a pass.
//
// NEVER POOLED. A target that is declared as history (TAAU history, froxel reprojection), a target
// whose first scheduled access is a read (its contents come from the previous frame), and a target
// no scheduled pass touches all stay permanent. A pooled target is only ever valid inside the
// frame that wrote it.

#include "RenderGraph.h"
#include "RenderResourceHandles.h"

#include <algorithm>
#include <array>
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
    Rhi::StorageFormat format = Rhi::StorageFormat::Unknown;
    Rhi::SamplerFilter min_filter = Rhi::SamplerFilter::Default;
    Rhi::SamplerFilter mag_filter = Rhi::SamplerFilter::Default;
    Rhi::SamplerWrap wrap_s = Rhi::SamplerWrap::Default;
    Rhi::SamplerWrap wrap_t = Rhi::SamplerWrap::Default;
    Rhi::SamplerWrap wrap_r = Rhi::SamplerWrap::Default;
    Rhi::SamplerCompare compare = Rhi::SamplerCompare::Disabled;
    bool has_border_color = false;
    std::array<float, 4> border_color{};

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

// Indices are relative to the supplied order, including when it is the compact live schedule.
inline std::vector<TransientLifetime>
DeriveTransientLifetimes(const RenderGraph& graph,
                         const std::vector<std::string>& order,
                         const std::vector<std::string>& resources,
                         const std::vector<std::string>& external_outputs = {}) {
    auto listed = [](const std::vector<std::string>& list, const std::string& name) {
        return std::find(list.begin(), list.end(), name) != list.end();
    };
    std::vector<TransientLifetime> lifetimes;
    lifetimes.reserve(resources.size());
    for (const auto& resource : resources)
        lifetimes.push_back({.resource = resource});
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto* node = graph.find_node(order[k]);
        if (!node)
            continue;
        for (auto& lifetime : lifetimes) {
            const auto& resource = lifetime.resource;
            const bool reads =
                listed(node->reads, resource) || listed(node->latest_writer_reads, resource);
            if (!reads && !listed(node->writes, resource))
                continue;
            if (!lifetime.touched()) {
                lifetime.first = static_cast<int>(k);
                lifetime.read_before_write = reads;
            }
            lifetime.last = static_cast<int>(k);
        }
    }
    for (auto& lifetime : lifetimes) {
        if (lifetime.touched() &&
            (graph.is_output(lifetime.resource) || listed(external_outputs, lifetime.resource))) {
            lifetime.last = static_cast<int>(order.size() - 1);
        }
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
    std::size_t declared_targets = 0;
    std::size_t declared_bytes = 0;
    std::size_t physical_objects = 0;
    std::size_t physical_bytes = 0;
    bool refused = false;
    std::size_t high_water_physical_bytes = 0;
    std::size_t peak_allocations = 0;       // physical objects, including unshared targets
    std::size_t peak_unaliased_targets = 0; // same workload without reuse
};

struct TransientTargetPlan {
    std::vector<TransientSlot> slots;
    std::vector<std::string> permanent; // targets that keep their own storage, in input order
    std::size_t permanent_bytes = 0;
    std::size_t declared_bytes = 0; // storage if every requested target owned its object
    std::vector<std::string> violations;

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
        result.declared_targets = permanent.size();
        result.declared_bytes = declared_bytes;
        result.physical_objects = slots.size() + permanent.size();
        result.physical_bytes = permanent_bytes;
        result.refused = !violations.empty();
        for (const TransientSlot& slot : slots) {
            result.declared_targets += slot.members.size();
            result.physical_bytes += slot.bytes;
            if (slot.members.size() > 1) {
                result.pooled_targets += slot.members.size();
                ++result.backing_objects;
                result.pooled_bytes += slot.bytes;
            } else {
                ++result.permanent_targets;
            }
        }
        result.permanent_targets += permanent.size();
        result.saved_bytes = result.declared_bytes - result.physical_bytes;
        result.high_water_pooled_bytes = result.pooled_bytes;
        result.high_water_physical_bytes = result.physical_bytes;
        result.peak_allocations = result.physical_objects;
        result.peak_unaliased_targets = result.declared_targets;
        return result;
    }

    // One line for logs: "pooled 2 / permanent 4, 1 shared object, 4 MiB saved".
    std::string describe() const {
        const TransientPoolStats s = stats();
        return "pooled " + std::to_string(s.pooled_targets) + " / permanent " +
               std::to_string(s.permanent_targets) + ", " + std::to_string(s.backing_objects) +
               " shared object(s), " + std::to_string(s.saved_bytes) + " bytes saved" +
               ", declared " + std::to_string(s.declared_targets) + " targets / " +
               std::to_string(s.declared_bytes) + " bytes, physical " +
               std::to_string(s.physical_objects) + " objects / " +
               std::to_string(s.physical_bytes) + " bytes, refused " +
               (s.refused ? "true" : "false");
    }
};

// Assign backing slots. Eligible targets are taken in order of first use; each joins the first slot
// of equal shape whose latest member ends strictly before it begins, or opens a new slot.
inline TransientTargetPlan
PlanTransientTargets(const RenderGraph& graph,
                     const std::vector<std::string>& order,
                     const std::vector<TransientTargetDesc>& targets,
                     const std::vector<std::string>& external_outputs = {}) {
    std::vector<std::string> names;
    names.reserve(targets.size());
    for (const TransientTargetDesc& target : targets)
        names.push_back(target.resource);
    const auto lifetimes = DeriveTransientLifetimes(graph, order, names, external_outputs);

    TransientTargetPlan plan;
    std::vector<std::size_t> eligible;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        plan.declared_bytes += targets[i].bytes;
        const TransientLifetime& lifetime = lifetimes[i];
        if (targets[i].history || !lifetime.touched() || lifetime.read_before_write) {
            plan.permanent.push_back(targets[i].resource);
            plan.permanent_bytes += targets[i].bytes;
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
            if (slot.shape == targets[i].shape && slot.bytes == targets[i].bytes &&
                slot.last < lifetime.first) {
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

// Independent of slot assignment: re-derive all spans and check every pair, including members
// separated by another member in an incorrectly ordered slot. Work is bounded by the requested
// targets and the static graph schedule; this runs only when a plan is rebuilt.
inline std::vector<std::string>
VerifyTransientTargetPlan(const RenderGraph& graph,
                          const std::vector<std::string>& order,
                          const std::vector<TransientTargetDesc>& targets,
                          const TransientTargetPlan& plan,
                          const std::vector<std::string>& external_outputs = {}) {
    std::vector<std::string> names;
    for (const auto& target : targets) {
        names.push_back(target.resource);
    }
    const auto lifetimes = DeriveTransientLifetimes(graph, order, names, external_outputs);
    std::vector<std::string> violations;
    const auto index_of = [&](const std::string& name) {
        return static_cast<std::size_t>(std::find(names.begin(), names.end(), name) -
                                        names.begin());
    };
    std::vector<std::size_t> occurrences(targets.size(), 0);
    const auto record = [&](const std::string& name) {
        const std::size_t index = index_of(name);
        if (index == targets.size()) {
            violations.push_back("unrequested target '" + name + "'");
        } else {
            ++occurrences[index];
        }
    };
    for (const auto& name : plan.permanent) {
        record(name);
    }
    for (const auto& slot : plan.slots) {
        for (std::size_t i = 0; i < slot.members.size(); ++i) {
            const auto& name = slot.members[i];
            record(name);
            const std::size_t index = index_of(name);
            if (index == targets.size()) {
                continue;
            }
            const auto& target = targets[index];
            const auto& lifetime = lifetimes[index];
            if (target.shape != slot.shape || target.bytes != slot.bytes) {
                violations.push_back("slot shape mismatch for '" + name + "'");
            }
            if (target.history) {
                violations.push_back("history target in slot: '" + name + "'");
            }
            if (!lifetime.touched()) {
                violations.push_back("untouched target in slot: '" + name + "'");
            }
            if (lifetime.read_before_write) {
                violations.push_back("read-before-write target in slot: '" + name + "'");
            }
            for (std::size_t j = i + 1; j < slot.members.size(); ++j) {
                const std::size_t other = index_of(slot.members[j]);
                if (other == targets.size() || !lifetime.touched() || !lifetimes[other].touched()) {
                    continue;
                }
                if (!(lifetime.last < lifetimes[other].first ||
                      lifetimes[other].last < lifetime.first)) {
                    violations.push_back("overlapping slot lifetimes: '" + name + "' and '" +
                                         slot.members[j] + "'");
                }
            }
        }
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (occurrences[i] != 1) {
            violations.push_back("target '" + names[i] + "' appears " +
                                 std::to_string(occurrences[i]) + " times (expected once)");
        }
    }
    return violations;
}

// Conservative refusal policy: every requested target keeps its own object, with diagnostics
// retained for the caller. No donor can be returned from this plan.
inline TransientTargetPlan
RefuseUnsafeTransientPlan(const std::vector<TransientTargetDesc>& targets,
                          const std::vector<std::string>& violations) {
    TransientTargetPlan plan;
    plan.violations = violations;
    for (const auto& target : targets) {
        plan.permanent.push_back(target.resource);
        plan.permanent_bytes += target.bytes;
    }
    plan.declared_bytes = plan.permanent_bytes;
    return plan;
}

inline TransientTargetPlan
PlanTransientTargetsChecked(const RenderGraph& graph,
                            const std::vector<std::string>& order,
                            const std::vector<TransientTargetDesc>& targets,
                            const std::vector<std::string>& external_outputs = {}) {
    auto plan = PlanTransientTargets(graph, order, targets, external_outputs);
    const auto violations =
        VerifyTransientTargetPlan(graph, order, targets, plan, external_outputs);
    if (!violations.empty())
        return RefuseUnsafeTransientPlan(targets, violations);
    return plan;
}

// Only charge the frame for descriptors used by retained passes. The static planner also serves
// allocation inventories, where an untouched object must instead be counted as permanent.
inline TransientTargetPlan
PlanFrameTransientTargets(const RenderGraph& graph,
                          const RenderGraphPlan& frame,
                          const std::vector<TransientTargetDesc>& targets) {
    if (!frame.unknown_inputs.empty())
        return RefuseUnsafeTransientPlan(targets, frame.unknown_inputs);

    std::vector<std::string> names;
    for (const auto& target : targets)
        names.push_back(target.resource);
    const auto spans = DeriveTransientLifetimes(graph, frame.live, names, frame.external_outputs);
    std::vector<TransientTargetDesc> active;
    active.reserve(targets.size());
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (spans[i].touched())
            active.push_back(targets[i]);
    }
    return PlanTransientTargetsChecked(graph, frame.live, active, frame.external_outputs);
}

// Keeps the high-water marks across schedule changes and resizes.
class TransientPoolTracker {
public:
    void record(const TransientTargetPlan& plan) {
        auto next = plan.stats();
        next.high_water_pooled_bytes = std::max(m_stats.high_water_pooled_bytes, next.pooled_bytes);
        next.high_water_physical_bytes =
            std::max(m_stats.high_water_physical_bytes, next.physical_bytes);
        next.peak_allocations = std::max(m_stats.peak_allocations, next.physical_objects);
        next.peak_unaliased_targets =
            std::max(m_stats.peak_unaliased_targets, next.declared_targets);
        m_stats = next;
    }
    const TransientPoolStats& stats() const {
        return m_stats;
    }

private:
    TransientPoolStats m_stats;
};

} // namespace Luminumbra::Rendering
