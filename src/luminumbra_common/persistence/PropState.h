#pragma once

#include "AuthorityContributor.h"
#include <array>
#include <cstdint>
#include <luminumbra/PropStory.h>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Props {

using Id = std::uint64_t;
using Region = std::array<std::int64_t, 2>;
inline constexpr std::uint32_t kStateVersion = 1, kDeltaVersion = 1, kProjectionVersion = 1;
inline constexpr std::size_t kPageBytes = 256 * 1024, kRootBytes = 16 * 1024, kPageCount = 8192,
                             kIndexBytes = 2 * 1024 * 1024;
inline constexpr std::string_view kIndexPath = "chunks/region/props.index";

struct Policy {
    enum class Cut : std::uint8_t {
        Builder,
        GroupGrant,
        Destroyer
    };
    enum class Salvage : std::uint8_t {
        Collect,
        Expire,
        Depot
    };
    enum class Adoption : std::uint8_t {
        NewOnly,
        VerifiedCopy,
        Unexplored
    };
    Cut cut = Cut::GroupGrant;
    Salvage salvage = Salvage::Collect;
    Adoption adoption = Adoption::NewOnly;
    bool operator==(const Policy&) const = default;
};
// Opt in to the extra section descriptor without changing existing checkpoint headers.
inline constexpr std::uint32_t kStoryCapability = 1u << 31;
struct Identity {
    std::string authority, baseline, simulation, scripts;
    std::uint32_t capabilities{};
    std::uint32_t codec = kStateVersion, delta = kDeltaVersion, projection = kProjectionVersion;
    std::uint32_t page_bytes = kPageBytes, pages = kPageCount;
    Policy policy;
    bool operator==(const Identity&) const = default;
};
// A missing identity is the legacy, prop-free profile. No implicit migration.
bool Compatible(const std::optional<Identity>& required, const std::optional<Identity>& offered);

enum class Source : std::uint8_t {
    Generated,
    Authored,
    Player,
    Mod
};
enum class Decision : std::uint8_t {
    Accepted,
    Rejected,
    Consumed,
    Removed
};
struct Creation {
    std::string kit, part;
    Source source{};
    Region origin_cell{};
    Id site{}, baseline_id{}, authority_revision{}, birth_tick{}, cost{};
    bool operator==(const Creation&) const = default;
};

// Rows are keyed by stable role, slot or entry ordinal. The codec admits only
// the listed fields in order. Signed coordinates use two's-complement words.
enum class Tag : std::uint16_t {
    Motion = 1, // i64 mm XYZ, f32 residual metres XYZ, XYZW, velocity XYZ, spin XYZ
    Body,       // grams, sleep ticks, suspension, wake cause, activation order
    Support,    // parent ID, capacity, load, sag
    Joint,      // coordinate, speed, target, turns, slack, pawl, latch, phase, cooldown, energy,
                // remainder
    Action,     // actor, reservation, sequence, progress, receipt
    Port,       // latch, pulse, sequence, balance, remainder
    Custody,    // item ID, container slot, order, portion, quantity
    Access,     // owner, lock, lid, revision
    Seat,       // occupant, controls, lease, safe exit XYZ
    Exposure,   // wet, snow, dirt, growth, rust, rot, wear, repair, remainder, last tick
    Fire,       // fuel, mode, heat, source, burn ticks, ember
    Light,      // dimmer, mode, low, high, recovery, charge
    Fracture,   // seam, child, damage, debris age, rest, cut ID, terrain revision
    Script,     // type, value
    Behaviour,  // stream, RNG counter, disabled reason, last consumed sequence
    Timer,      // due, event
    Pending,    // due, event, sequence, actor, argument
    Cursor,     // transaction, event, work
    Story       // packed UNORM8 age, neglect, burn, flood line, damage (low byte first)
};
using Row = std::vector<std::uint64_t>;
using Section = std::map<std::uint32_t, Row>;
using Components = std::map<Tag, Section>;
struct Record {
    Id id{}, generation{}, revision{}, group{};
    Region owner{};
    Creation creation;
    Decision decision{};
    std::uint32_t reason{};
    Components components;
    StoryState story{};

    [[nodiscard]] StoryPlacement Placement() const {
        return {story, creation.birth_tick};
    }
    bool operator==(const Record&) const = default;
};
struct Receipt {
    Id actor{}, request{}, sequence{}, tick{}, target{}, generation{};
    std::uint32_t outcome{};
    bool operator==(const Receipt&) const = default;
};
struct Event {
    Id sequence{}, ordinal{}, tick{}, target{}, generation{}, revision{};
    std::uint32_t feedback{};
    bool operator==(const Event&) const = default;
};
struct State {
    Identity identity;
    Id tick{}, allocator{1}, sequence{}, event_cursor{};
    std::vector<Record> roots;
    std::vector<Receipt> commands;
    std::map<Id, Id> consumed; // per-actor high water survives receipt eviction
    std::vector<Event> pending;
    std::map<Id, std::string> islands; // group to bounded solver continuation
};
enum class Operation : std::uint8_t {
    Create,
    Update,
    Transfer,
    Remove
};
struct Change {
    Operation operation{};
    Id id{}, generation{}, previous{}, revision{};
    std::optional<Record> creation;
    std::optional<Region> destination;
    Components values;
    std::uint32_t
        reset{}; // restore entire named sections from immutable defaults, including absence
    std::uint32_t reason{}, feedback{};
    std::optional<StoryState> story{}; // Explicit base edit only. Zero clears the story.
};
struct Delta {
    Identity identity;
    Id base{}, sequence{}, tick{}, allocator{};
    std::vector<Change> changes;
    std::optional<Receipt> command;
    std::map<Id, std::string> islands;
};
struct Defaults {
    std::string baseline;
    std::map<std::pair<std::string, std::string>, Components> parts;
};

enum class Request {
    New,
    Duplicate,
    Stale
};
Request Lookup(const State&, Id actor, Id request, Receipt& prior);
std::string EncodeDelta(const Delta&);
bool Apply(State&, std::string_view bytes, const Defaults&);

struct Checkpoint {
    std::string index;
    std::map<std::string, std::string> pages;
};
bool Compact(const State&, const Defaults&, Checkpoint&);
bool Resolve(const Checkpoint&, const Defaults&, const Identity& expected, State&);
std::string Canonical(const State&, std::optional<Region> region = std::nullopt);

class PropContribution final : public Persistence::IAuthorityStateContributor {
public:
    bool Stage(const State&);
    std::string_view contributor_id() const noexcept override {
        return "luminumbra.prop_state.v1";
    }
    std::string_view canonical_state() const noexcept override {
        return m_bytes;
    }

private:
    std::string m_bytes;
};
} // namespace Luminumbra::Props
