#include "body/FeatureRegistry.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace luminumbra::body {
namespace {

constexpr const char* kHostModule = "body.host-services";

class Trace {
public:
    void Byte(std::uint8_t b) noexcept {
        hash_ ^= b;
        hash_ *= 1099511628211ull;
    }
    void U16(std::uint32_t v) noexcept {
        Byte(static_cast<std::uint8_t>(v));
        Byte(static_cast<std::uint8_t>(v >> 8));
    }
    void U32(std::uint32_t v) noexcept {
        U16(v & 0xFFFFu);
        U16(v >> 16);
    }
    void I32(std::int32_t v) noexcept {
        U32(static_cast<std::uint32_t>(v));
    }
    void I64(std::int64_t v) noexcept {
        U32(static_cast<std::uint32_t>(static_cast<std::uint64_t>(v)));
        U32(static_cast<std::uint32_t>(static_cast<std::uint64_t>(v) >> 32));
    }
    void Bytes(const std::uint8_t* data, std::size_t size) noexcept {
        U16(static_cast<std::uint32_t>(size));
        for (std::size_t i = 0; i < size; ++i) {
            Byte(data[i]);
        }
    }
    void Call(char kind, std::uint16_t module, FeatureStatus status) noexcept {
        Byte(static_cast<std::uint8_t>(kind));
        U16(module);
        Byte(static_cast<std::uint8_t>(status));
    }
    [[nodiscard]] std::uint64_t hash() const noexcept {
        return hash_;
    }

private:
    std::uint64_t hash_ = 14695981039346656037ull;
};

bool SameDescription(const FeatureDesc& d, const ResolvedFeature& f) {
    return d.id == f.id && d.module == f.module && d.api_major == f.api_major &&
           d.api_minor == f.api_minor && d.state_schema == f.state_schema &&
           d.state_bytes == f.state_bytes && d.residency == f.residency && d.phase == f.phase &&
           d.writes == f.writes;
}

bool AddChecked(std::int64_t& total, std::int64_t value) {
    const std::int64_t limit = std::numeric_limits<std::int32_t>::max();
    total += value;
    return total <= limit && total >= -limit;
}

GraphError Error(std::string rule, std::string message) {
    return {std::move(rule), std::move(message)};
}

} // namespace

FeatureStatus QueryGate::Cast(const WorldQuery& query, WorldHit& hit) noexcept {
    ++counters_.attempted;
    if (world_ == nullptr || used_ >= feature_budget_ || tick_remaining_ == 0) {
        ++counters_.refused;
        hit = {};
        return FeatureStatus::Refused;
    }
    ++used_;
    --tick_remaining_;
    ++counters_.accepted;
    counters_.peak = std::max(counters_.peak, used_);
    hit = world_->Cast(query);
    return FeatureStatus::Ok;
}

FeatureRegistry::~FeatureRegistry() {
    Shutdown();
}

bool FeatureRegistry::Bind(std::shared_ptr<const Feature> feature, GraphError& error) {
    if (compiled_ || stopped_) {
        error = Error("graph.state", "features bind only before compile");
        return false;
    }
    if (!feature) {
        error = Error("graph.bind", "null feature implementation");
        return false;
    }
    if (bound_.size() >= kMaxProfileFeatures) {
        error = Error("graph.count", "more than 32 feature implementations");
        return false;
    }
    const FeatureDesc desc = feature->describe();
    for (const auto& other : bound_) {
        if (other->describe().id == desc.id) {
            error = Error("graph.duplicate", "feature " + desc.id + " is bound twice");
            return false;
        }
    }
    bound_.push_back(std::move(feature));
    return true;
}

void FeatureRegistry::Reset() noexcept {
    if (modules_) {
        (void)modules_->shutdown();
    }
    modules_.reset();
    services_.clear();
    nodes_.clear();
    order_ids_.clear();
    profile_.reset();
    rig_ = nullptr;
    compiled_ = false;
}

bool FeatureRegistry::StartFeature(void* context) noexcept {
    const auto* service = static_cast<const Service*>(context);
    const Node& node = service->registry->nodes_[service->node];
    try {
        return node.impl->validate(*node.declared, *service->registry->rig_) == FeatureStatus::Ok;
    } catch (...) {
        return false;
    }
}

void FeatureRegistry::StopFeature(void* context) noexcept {
    (void)context;
}

bool FeatureRegistry::Compile(std::shared_ptr<const BodyProfile> profile,
                              const RigGeometry& rig,
                              std::span<const std::string> host_services,
                              GraphError& error) {
    if (compiled_ || stopped_) {
        error = Error("graph.state", "graph is already compiled");
        return false;
    }
    if (!profile) {
        error = Error("graph.profile", "no profile");
        return false;
    }
    const auto refuse = [&](std::string rule, std::string message) {
        Reset();
        error = Error(std::move(rule), std::move(message));
        return false;
    };

    // Bind implementations to declarations. Implementations of disabled features stay dormant.
    std::map<std::string, std::shared_ptr<const Feature>> by_id;
    for (const auto& impl : bound_) {
        const FeatureDesc desc = impl->describe();
        const bool disabled =
            std::binary_search(profile->disabled.begin(), profile->disabled.end(), desc.id);
        if (disabled) {
            continue;
        }
        const ResolvedFeature* declared = profile->find(desc.id);
        if (declared == nullptr) {
            return refuse("graph.unknown", "feature " + desc.id + " is not in the profile");
        }
        if (!SameDescription(desc, *declared)) {
            return refuse("graph.describe", "feature " + desc.id + " differs from its declaration");
        }
        by_id.emplace(desc.id, impl);
    }
    std::uint32_t exclusive = 0;
    for (const ResolvedFeature& f : profile->features) {
        if (by_id.count(f.id) == 0) {
            return refuse("graph.missing", "feature " + f.id + " has no implementation");
        }
        if ((exclusive & f.writes & kExclusiveWrites) != 0) {
            return refuse("graph.writer", "feature " + f.id + " writes an exclusive channel twice");
        }
        exclusive |= f.writes & kExclusiveWrites;
    }

    // Stable phase order.
    std::map<std::string, std::vector<std::string>> after;
    for (const ResolvedFeature& f : profile->features) {
        auto& edges = after[f.id];
        for (const std::string& dep : f.after) {
            if (profile->find(dep) != nullptr) {
                edges.push_back(dep);
            }
        }
        for (const std::string& next : f.before) {
            if (profile->find(next) != nullptr) {
                after[next].push_back(f.id);
            }
        }
    }
    std::vector<Luminumbra::PhaseTask> tasks;
    for (const ResolvedFeature& f : profile->features) {
        auto edges = after[f.id];
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        tasks.push_back({f.id, std::string(kFeaturePhases[f.phase]), std::move(edges)});
    }
    const std::vector<std::string> phases(kFeaturePhases.begin(), kFeaturePhases.end());
    Luminumbra::PhaseScheduler scheduler;
    switch (scheduler.compile(phases, tasks)) {
        case Luminumbra::ScheduleResult::Ok:
            break;
        case Luminumbra::ScheduleResult::Cycle:
            return refuse("graph.cycle", "feature ordering has a cycle");
        case Luminumbra::ScheduleResult::LaterPhaseDependency:
            return refuse("graph.phase", "a feature runs after a feature of a later phase");
        default:
            return refuse("graph.schedule", "feature ordering was refused");
    }

    profile_ = std::move(profile);
    rig_ = &rig;
    for (const auto& phase : scheduler.ordered_ids()) {
        for (const std::string& id : phase) {
            nodes_.push_back({profile_->find(id), by_id.at(id)});
            order_ids_.push_back(id);
        }
    }

    // Service lifetime: startup validates every enabled feature.
    modules_ = std::make_unique<Luminumbra::ModuleRegistry>();
    services_.resize(nodes_.size());
    if (!host_services.empty()) {
        if (profile_->find(kHostModule) != nullptr) {
            return refuse("graph.unknown", "a feature uses the reserved host module ID");
        }
        Luminumbra::ModuleDescriptor host;
        host.id = kHostModule;
        host.provides.assign(host_services.begin(), host_services.end());
        if (modules_->register_module(host) != Luminumbra::ModuleResult::Ok) {
            return refuse("graph.service", "host services were refused");
        }
    }
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        services_[i] = {this, i};
        Luminumbra::ModuleDescriptor module;
        module.id = nodes_[i].declared->id;
        module.provides = nodes_[i].declared->provides;
        module.requires_services = nodes_[i].declared->services;
        module.startup = &FeatureRegistry::StartFeature;
        module.shutdown = &FeatureRegistry::StopFeature;
        module.context = &services_[i];
        if (modules_->register_module(module) != Luminumbra::ModuleResult::Ok) {
            return refuse("graph.service", "feature " + module.id + " services were refused");
        }
    }
    switch (modules_->startup()) {
        case Luminumbra::ModuleResult::Ok:
            break;
        case Luminumbra::ModuleResult::StartupFailed:
            return refuse("graph.validate", "a feature refused the profile or rig");
        default:
            return refuse("graph.service", "feature services did not start");
    }
    compiled_ = true;
    return true;
}

const FeatureRegistry::Node* FeatureRegistry::FindByModule(std::uint16_t module) const noexcept {
    for (const Node& node : nodes_) {
        if (node.declared->module == module) {
            return &node;
        }
    }
    return nullptr;
}

bool FeatureRegistry::Initialize(const SpawnView& spawn,
                                 std::vector<ModuleSlice>& slices,
                                 GraphError& error) {
    if (!running()) {
        error = Error("graph.state", "graph is not running");
        return false;
    }
    std::vector<ModuleSlice> scratch;
    for (const Node& node : nodes_) {
        const ResolvedFeature& f = *node.declared;
        if (f.residency != FeatureResidency::Authority) {
            continue;
        }
        std::vector<std::uint8_t> bytes(f.state_bytes);
        StateBuffer out{bytes.data(), f.state_bytes, 0};
        FeatureStatus status = FeatureStatus::Fault;
        try {
            status = node.impl->initialize(spawn, out);
        } catch (...) {
            status = FeatureStatus::Fault;
        }
        if (status != FeatureStatus::Ok || out.size > out.capacity) {
            error = Error("graph.initialize", "feature " + f.id + " failed to initialize");
            return false;
        }
        bytes.resize(out.size);
        scratch.push_back({f.module, f.state_schema, std::move(bytes)});
    }
    std::sort(scratch.begin(), scratch.end(), [](const ModuleSlice& a, const ModuleSlice& b) {
        return a.module_id < b.module_id;
    });
    slices = std::move(scratch);
    return true;
}

StepResult
FeatureRegistry::Step(const TickView& tick, std::vector<ModuleSlice>& slices, WorldQueries* world) {
    StepResult result;
    Trace trace;
    trace.U32(tick.tick);
    const auto fail = [&](const char* rule) {
        result.published = false;
        result.fault = rule;
        result.resolved = {};
        result.events.clear();
        result.trace = trace.hash();
        return result;
    };
    if (!running()) {
        return fail("graph.state");
    }

    // Current state by module.
    const auto slice_of = [&](std::uint16_t module) -> const ModuleSlice* {
        for (const ModuleSlice& s : slices) {
            if (s.module_id == module) {
                return &s;
            }
        }
        return nullptr;
    };
    std::vector<StateView> views(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const ResolvedFeature& f = *nodes_[i].declared;
        if (f.residency != FeatureResidency::Authority) {
            continue;
        }
        const ModuleSlice* s = slice_of(f.module);
        if (s == nullptr || s->version != f.state_schema || s->bytes.size() > f.state_bytes) {
            return fail("graph.state_slice");
        }
        views[i] = {s->bytes.data(), static_cast<std::uint16_t>(s->bytes.size())};
    }

    // Propose.
    std::vector<FeatureProposal> proposals(nodes_.size());
    std::vector<bool> proposed(nodes_.size(), false);
    std::uint32_t tick_queries = profile_->limits.queries_per_tick;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const ResolvedFeature& f = *nodes_[i].declared;
        if (f.residency != FeatureResidency::Authority) {
            continue; // cosmetic features never run in the authoritative step
        }
        QueryGate gate(world, f.queries, tick_queries, result.queries);
        FeatureStatus status = FeatureStatus::Fault;
        try {
            status = nodes_[i].impl->propose(tick, views[i], gate, proposals[i]);
        } catch (...) {
            status = FeatureStatus::Fault;
        }
        trace.Call('p', f.module, status);
        if (status == FeatureStatus::Fault) {
            return fail("graph.fault");
        }
        if (status == FeatureStatus::Refused) {
            proposals[i] = {};
            continue;
        }
        const FeatureProposal& p = proposals[i];
        if ((p.writes & ~f.writes) != 0) {
            return fail("graph.undeclared_write");
        }
        if (p.cost < 0) {
            return fail("graph.cost");
        }
        proposed[i] = true;
        ++result.proposals;
        trace.U32(p.writes);
        trace.I32(p.root_priority);
        for (const std::int32_t v : p.root_velocity_mm_s) {
            trace.I32(v);
        }
        for (const std::int32_t v : p.additive_mm_s2) {
            trace.I32(v);
        }
        trace.I32(p.speed_cap_mm_s);
        trace.I32(p.cost);
    }

    // Arbitrate: one root proposal, additive forces in order, intersected
    // constraints, accepted costs charged once.
    std::size_t root = nodes_.size();
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (proposed[i] && (proposals[i].writes & kWriteRoot) != 0 &&
            (root == nodes_.size() || proposals[i].root_priority > proposals[root].root_priority)) {
            root = i;
        }
    }
    std::vector<bool> accepted(nodes_.size(), false);
    std::array<std::int64_t, 3> additive{};
    FeatureResolved& resolved = result.resolved;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (!proposed[i]) {
            continue;
        }
        const FeatureProposal& p = proposals[i];
        if ((p.writes & kWriteRoot) != 0 && i != root) {
            continue; // a losing root proposal is rejected whole
        }
        accepted[i] = true;
        ++result.accepted;
        if (i == root) {
            resolved.root_velocity_mm_s = p.root_velocity_mm_s;
            resolved.root_module = nodes_[i].declared->module;
        }
        if ((p.writes & kWriteAdditive) != 0) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (!AddChecked(additive[axis], p.additive_mm_s2[axis])) {
                    return fail("graph.overflow");
                }
            }
        }
        if ((p.writes & kWriteConstraint) != 0) {
            resolved.speed_cap_mm_s = std::min(resolved.speed_cap_mm_s, p.speed_cap_mm_s);
        }
        if ((p.writes & kWriteCost) != 0) {
            resolved.cost += p.cost;
        }
    }
    for (std::size_t axis = 0; axis < 3; ++axis) {
        resolved.additive_mm_s2[axis] = static_cast<std::int32_t>(additive[axis]);
    }
    trace.U16(resolved.root_module);
    trace.I32(resolved.speed_cap_mm_s);
    trace.I64(resolved.cost);

    // Settle into scratch; publish only if every feature settles.
    std::vector<std::vector<std::uint8_t>> next(nodes_.size());
    // Sized for the absolute ceiling; each feature sees a cleared prefix of its declared count.
    std::array<FeatureEvent, kFeatureEventsCeiling> event_storage{};
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const ResolvedFeature& f = *nodes_[i].declared;
        if (f.residency != FeatureResidency::Authority) {
            continue;
        }
        const std::size_t capacity = f.state_bytes;
        next[i].assign(capacity, 0);
        StateBuffer out{next[i].data(), static_cast<std::uint16_t>(capacity), 0};
        std::fill_n(event_storage.begin(), f.events, FeatureEvent{});
        EventBuffer events{event_storage.data(), f.events, 0};
        const ResultView view{tick.tick, proposed[i], accepted[i], resolved};
        FeatureStatus status = FeatureStatus::Fault;
        try {
            status = nodes_[i].impl->settle(view, views[i], out, events);
        } catch (...) {
            status = FeatureStatus::Fault;
        }
        trace.Call('s', f.module, status);
        if (status != FeatureStatus::Ok) {
            return fail("graph.fault");
        }
        if (out.size > out.capacity) {
            return fail("graph.escaped_slice");
        }
        if (events.count > events.capacity) {
            return fail("graph.events");
        }
        next[i].resize(out.size);
        trace.Bytes(next[i].data(), next[i].size());
        for (std::uint16_t e = 0; e < events.count; ++e) {
            trace.U16(event_storage[e].code);
            trace.I32(event_storage[e].value);
            result.events.push_back(event_storage[e]);
        }
    }

    // Publish.
    std::vector<ModuleSlice> published;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const ResolvedFeature& f = *nodes_[i].declared;
        if (f.residency == FeatureResidency::Authority) {
            published.push_back({f.module, f.state_schema, std::move(next[i])});
        }
    }
    std::sort(published.begin(), published.end(), [](const ModuleSlice& a, const ModuleSlice& b) {
        return a.module_id < b.module_id;
    });
    slices = std::move(published);
    result.published = true;
    result.trace = trace.hash();
    return result;
}

bool FeatureRegistry::Encode(const std::vector<ModuleSlice>& slices,
                             std::vector<std::uint8_t>& out,
                             GraphError& error) const {
    if (!running()) {
        error = Error("graph.state", "graph is not running");
        return false;
    }
    std::size_t authority = 0;
    for (const Node& node : nodes_) {
        authority += node.declared->residency == FeatureResidency::Authority ? 1u : 0u;
    }
    if (slices.size() != authority) {
        error = Error("graph.encode", "slices do not match the graph");
        return false;
    }
    std::vector<std::uint8_t> bytes{kSliceRecordVersion, static_cast<std::uint8_t>(slices.size())};
    std::uint16_t previous = 0;
    for (const ModuleSlice& slice : slices) {
        const Node* node = FindByModule(slice.module_id);
        if (node == nullptr || slice.module_id <= previous ||
            node->declared->residency != FeatureResidency::Authority ||
            slice.version != node->declared->state_schema ||
            slice.bytes.size() > node->declared->state_bytes) {
            error = Error("graph.encode", "slices do not match the graph");
            return false;
        }
        previous = slice.module_id;
        std::vector<std::uint8_t> canonical(node->declared->state_bytes);
        StateBuffer buffer{canonical.data(), node->declared->state_bytes, 0};
        FeatureStatus status = FeatureStatus::Fault;
        try {
            status = node->impl->encode(
                {slice.bytes.data(), static_cast<std::uint16_t>(slice.bytes.size())}, buffer);
        } catch (...) {
            status = FeatureStatus::Fault;
        }
        if (status != FeatureStatus::Ok || buffer.size > buffer.capacity) {
            error = Error("graph.encode", "feature " + node->declared->id + " failed to encode");
            return false;
        }
        bytes.push_back(static_cast<std::uint8_t>(slice.module_id));
        bytes.push_back(static_cast<std::uint8_t>(slice.module_id >> 8));
        bytes.push_back(static_cast<std::uint8_t>(slice.version));
        bytes.push_back(static_cast<std::uint8_t>(slice.version >> 8));
        bytes.push_back(static_cast<std::uint8_t>(buffer.size));
        bytes.push_back(static_cast<std::uint8_t>(buffer.size >> 8));
        bytes.insert(bytes.end(), canonical.begin(), canonical.begin() + buffer.size);
    }
    out = std::move(bytes);
    return true;
}

bool FeatureRegistry::Restore(std::span<const std::uint8_t> bytes,
                              std::vector<ModuleSlice>& slices,
                              GraphError& error) const {
    if (!running()) {
        error = Error("graph.state", "graph is not running");
        return false;
    }
    const auto refuse = [&](const std::string& message) {
        error = Error("graph.restore", message);
        return false;
    };
    // Expected modules in record order: enabled authority features, ascending module.
    std::vector<const Node*> expected;
    for (const Node& node : nodes_) {
        if (node.declared->residency == FeatureResidency::Authority) {
            expected.push_back(&node);
        }
    }
    std::sort(expected.begin(), expected.end(), [](const Node* a, const Node* b) {
        return a->declared->module < b->declared->module;
    });
    std::size_t at = 0;
    const auto u8 = [&](std::uint32_t& v) {
        if (at >= bytes.size()) {
            return false;
        }
        v = bytes[at++];
        return true;
    };
    const auto u16 = [&](std::uint32_t& v) {
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
        if (!u8(lo) || !u8(hi)) {
            return false;
        }
        v = lo | (hi << 8);
        return true;
    };
    std::uint32_t version = 0;
    std::uint32_t count = 0;
    if (!u8(version) || version != kSliceRecordVersion || !u8(count) || count != expected.size()) {
        return refuse("slice record header does not match the graph");
    }
    std::vector<ModuleSlice> scratch;
    for (const Node* node : expected) {
        const ResolvedFeature& f = *node->declared;
        std::uint32_t module = 0;
        std::uint32_t schema = 0;
        std::uint32_t size = 0;
        if (!u16(module) || !u16(schema) || !u16(size) || module != f.module ||
            schema != f.state_schema || size > f.state_bytes || bytes.size() - at < size) {
            return refuse("slice for module " + std::to_string(f.module) + " is malformed");
        }
        std::vector<std::uint8_t> state(f.state_bytes);
        StateBuffer out{state.data(), f.state_bytes, 0};
        std::uint16_t consumed = 0;
        FeatureStatus status = FeatureStatus::Fault;
        try {
            status = node->impl->restore(
                {bytes.data() + at, static_cast<std::uint16_t>(size)}, out, consumed);
        } catch (...) {
            status = FeatureStatus::Fault;
        }
        if (status != FeatureStatus::Ok || out.size > out.capacity || consumed != size) {
            return refuse("feature " + f.id + " refused its canonical state");
        }
        at += size;
        state.resize(out.size);
        scratch.push_back({f.module, f.state_schema, std::move(state)});
    }
    if (at != bytes.size()) {
        return refuse("slice record has trailing bytes");
    }
    slices = std::move(scratch);
    return true;
}

void FeatureRegistry::Shutdown() noexcept {
    if (stopped_) {
        return;
    }
    stopped_ = true;
    if (modules_) {
        (void)modules_->shutdown();
    }
}

} // namespace luminumbra::body
