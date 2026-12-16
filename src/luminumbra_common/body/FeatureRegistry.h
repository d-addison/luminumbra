#pragma once

// Body feature graph: binds feature implementations to a compiled BodyProfile,
// orders them, and runs one bounded authoritative step.
//
//   Compile   implementations are bound by stable ID (at most kMaxProfileFeatures);
//             each must describe exactly what the profile declared. Exclusive
//             write channels admit one writer. Order comes from PhaseScheduler
//             (fixed phases, ascending ID among ready features; `before` edges
//             become `after` edges of the named feature), so a cycle or a
//             dependency on a later phase refuses. Service lifetime comes from
//             ModuleRegistry: startup validates every enabled feature against the
//             profile and rig, shutdown quiesces the graph.
//   Initialize  builds the owner state slices for a spawn.
//   Step      propose (const, bounded world queries) -> arbitration -> settle
//             (capacity-bounded state and events). Arbitration accepts one root
//             proposal (highest priority, then earliest in order), sums additive
//             forces in order, intersects constraints (lowest speed cap) and
//             charges each accepted proposal's cost exactly once. A fault, an
//             undeclared write, an escaped state slice or an event overflow fails
//             the whole tick before publication: the caller's slices are unchanged.
//   Encode/Restore  canonical slice record; restore decodes into scratch, demands
//             the exact module order and rejects trailing bytes.
//
// Implementations for features the profile disabled stay dormant: they are never
// called and never query the world. The trace hash covers callback outcomes only,
// so a built-in feature and a trusted native equivalent produce the same trace.

#include "body/BodyProfile.h"
#include "body/BodyState.h"
#include "core/ModuleRegistry.h"
#include "core/PhaseScheduler.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace luminumbra::body {

enum class FeatureStatus : std::uint8_t {
    Ok = 0,
    Refused = 1, // the callback declines (no proposal, query refused, state invalid)
    Fault = 2,   // authoritative failure: the tick is not published
};

// What an implementation claims. Must equal the profile declaration.
struct FeatureDesc {
    std::string id;
    std::uint16_t module = 0;
    std::uint16_t api_major = kFeatureApiMajor;
    std::uint16_t api_minor = kFeatureApiMinor;
    std::uint16_t state_schema = 0;
    std::uint16_t state_bytes = 0;
    FeatureResidency residency = FeatureResidency::Authority;
    std::uint8_t phase = 0;
    std::uint32_t writes = 0;
};

struct SpawnView {
    std::uint32_t tick = 0;
    std::uint64_t seed = 0;
};

struct TickView {
    std::uint32_t tick = 0;
    std::uint64_t verbs_down = 0;  // core/handling verbs pressed this tick, by VerbIndex
    std::uint16_t module_verb = 0; // module namespace verb owner, 0 when none
};

struct StateView {
    const std::uint8_t* data = nullptr;
    std::uint16_t size = 0;
};

// Host-owned output buffer. A callback writes at most `capacity` bytes and sets
// `size`; a size beyond capacity is an escaped slice and faults the tick.
struct StateBuffer {
    std::uint8_t* data = nullptr;
    std::uint16_t capacity = 0;
    std::uint16_t size = 0;
};

struct FeatureProposal {
    std::uint32_t writes = 0; // FeatureWrite channels this proposal touches
    std::int32_t root_priority = 0;
    std::array<std::int32_t, 3> root_velocity_mm_s{};
    std::array<std::int32_t, 3> additive_mm_s2{};
    std::int32_t speed_cap_mm_s = 0; // with kWriteConstraint
    std::int32_t cost = 0;           // with kWriteCost, charged once if accepted
};

struct FeatureResolved {
    std::array<std::int32_t, 3> root_velocity_mm_s{};
    std::array<std::int32_t, 3> additive_mm_s2{};
    std::int32_t speed_cap_mm_s = INT32_MAX;
    std::int64_t cost = 0;
    std::uint16_t root_module = 0; // module of the accepted root proposal, 0 when none
};

struct ResultView {
    std::uint32_t tick = 0;
    bool proposed = false;
    bool accepted = false;
    FeatureResolved resolved;
};

struct FeatureEvent {
    std::uint16_t code = 0;
    std::int32_t value = 0;
};

struct EventBuffer {
    FeatureEvent* data = nullptr;
    std::uint16_t capacity = 0;
    std::uint16_t count = 0;
};

struct WorldQuery {
    std::array<std::int32_t, 3> origin_mm{};
    std::array<std::int32_t, 3> direction_mm{};
};

struct WorldHit {
    bool hit = false;
    std::int32_t distance_mm = 0;
    std::uint32_t material = 0;
};

// The host's world queries. Called only through a QueryGate.
class WorldQueries {
public:
    virtual ~WorldQueries() = default;
    virtual WorldHit Cast(const WorldQuery& query) noexcept = 0;
};

struct QueryCounters {
    std::uint32_t attempted = 0;
    std::uint32_t accepted = 0;
    std::uint32_t refused = 0;
    std::uint32_t peak = 0; // most accepted by one feature in one tick
    friend bool operator==(const QueryCounters&, const QueryCounters&) = default;
};

// Per-feature, per-tick query budget handed to propose. Valid only during the call.
class QueryGate {
public:
    QueryGate(WorldQueries* world,
              std::uint32_t feature_budget,
              std::uint32_t& tick_remaining,
              QueryCounters& counters) noexcept
        : world_(world)
        , feature_budget_(feature_budget)
        , tick_remaining_(tick_remaining)
        , counters_(counters) {}

    FeatureStatus Cast(const WorldQuery& query, WorldHit& hit) noexcept;
    [[nodiscard]] std::uint32_t used() const noexcept {
        return used_;
    }

private:
    WorldQueries* world_;
    std::uint32_t feature_budget_;
    std::uint32_t& tick_remaining_;
    QueryCounters& counters_;
    std::uint32_t used_ = 0;
};

// Internal feature contract. Callbacks are const and must be deterministic.
class Feature {
public:
    virtual ~Feature() = default;
    [[nodiscard]] virtual FeatureDesc describe() const = 0;
    virtual FeatureStatus validate(const ResolvedFeature& declared,
                                   const RigGeometry& rig) const = 0;
    virtual FeatureStatus initialize(const SpawnView& spawn, StateBuffer& state) const = 0;
    virtual FeatureStatus propose(const TickView& tick,
                                  const StateView& state,
                                  QueryGate& queries,
                                  FeatureProposal& proposal) const = 0;
    virtual FeatureStatus settle(const ResultView& result,
                                 const StateView& state,
                                 StateBuffer& next,
                                 EventBuffer& events) const = 0;
    virtual FeatureStatus encode(const StateView& state, StateBuffer& canonical) const = 0;
    // Decodes canonical bytes into `scratch`; `consumed` must equal the input size.
    virtual FeatureStatus
    restore(const StateView& canonical, StateBuffer& scratch, std::uint16_t& consumed) const = 0;
};

struct GraphError {
    std::string rule;
    std::string message;
};

struct StepResult {
    bool published = false;
    std::string fault; // rule of the failure when not published
    FeatureResolved resolved;
    std::vector<FeatureEvent> events;
    QueryCounters queries;
    std::uint32_t proposals = 0; // features that proposed
    std::uint32_t accepted = 0;  // proposals accepted by arbitration
    std::uint64_t trace = 0;
};

inline constexpr std::uint8_t kSliceRecordVersion = 1;

class FeatureRegistry {
public:
    FeatureRegistry() = default;
    ~FeatureRegistry();
    FeatureRegistry(const FeatureRegistry&) = delete;
    FeatureRegistry& operator=(const FeatureRegistry&) = delete;
    FeatureRegistry(FeatureRegistry&&) = delete;
    FeatureRegistry& operator=(FeatureRegistry&&) = delete;

    // Binds one implementation before Compile. Refuses a 33rd binding, a
    // duplicate ID and binding after Compile.
    bool Bind(std::shared_ptr<const Feature> feature, GraphError& error);

    // Compiles the graph and starts its services. Transactional: on refusal no
    // service stays started and the bindings are kept for another attempt.
    bool Compile(std::shared_ptr<const BodyProfile> profile,
                 const RigGeometry& rig,
                 std::span<const std::string> host_services,
                 GraphError& error);

    // Owner state for a spawn: one slice per enabled authority feature, ascending module.
    bool Initialize(const SpawnView& spawn, std::vector<ModuleSlice>& slices, GraphError& error);

    // One authoritative tick. On failure `slices` is unchanged and nothing is published.
    StepResult Step(const TickView& tick, std::vector<ModuleSlice>& slices, WorldQueries* world);

    bool Encode(const std::vector<ModuleSlice>& slices,
                std::vector<std::uint8_t>& out,
                GraphError& error) const;
    bool Restore(std::span<const std::uint8_t> bytes,
                 std::vector<ModuleSlice>& slices,
                 GraphError& error) const;

    // Quiesces the graph: no callback runs after this returns.
    void Shutdown() noexcept;

    [[nodiscard]] bool running() const noexcept {
        return compiled_ && !stopped_;
    }
    // Enabled feature IDs in execution order.
    [[nodiscard]] const std::vector<std::string>& order() const noexcept {
        return order_ids_;
    }
    [[nodiscard]] std::size_t bound() const noexcept {
        return bound_.size();
    }

private:
    struct Node {
        const ResolvedFeature* declared = nullptr;
        std::shared_ptr<const Feature> impl;
    };
    struct Service {
        FeatureRegistry* registry = nullptr;
        std::size_t node = 0;
    };

    [[nodiscard]] const Node* FindByModule(std::uint16_t module) const noexcept;
    static bool StartFeature(void* context) noexcept;
    static void StopFeature(void* context) noexcept;
    void Reset() noexcept;

    std::vector<std::shared_ptr<const Feature>> bound_;
    std::shared_ptr<const BodyProfile> profile_;
    const RigGeometry* rig_ = nullptr;
    std::vector<Node> nodes_; // execution order
    std::vector<std::string> order_ids_;
    std::vector<Service> services_;
    std::unique_ptr<Luminumbra::ModuleRegistry> modules_;
    bool compiled_ = false;
    bool stopped_ = false;
};

} // namespace luminumbra::body
