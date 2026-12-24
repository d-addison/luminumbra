#include "ai/CreatureBodyCodec.h"

#include "ai/CreatureCoarse.h"
#include "body/BodyContinuation.h"
#include "body/BodyRecordFields.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "props/PropCodec.h"

#include <entt/entity/registry.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace luminumbra::ai {
namespace {
namespace C = Luminumbra::Components;
namespace fields = body::record_fields;
namespace binary = Luminumbra::Props::Codec;
using binary::Require;

constexpr std::uint64_t kIdentityLimit = std::uint64_t{1} << 63;

// No animal is larger than this, and sweeps add these values without overflow.
constexpr std::int64_t kShapeLimitMm = 32768;

bool ValidShape(const body::SweepShape& shape) {
    const auto inside = [](std::int64_t v) {
        return v >= -kShapeLimitMm && v <= kShapeLimitMm;
    };
    const auto within = [&](const body::Vec3i& vec) {
        return inside(vec.x) && inside(vec.y) && inside(vec.z);
    };
    if (!within(shape.a) || !within(shape.b) || !within(shape.half_mm) || !inside(shape.radius))
        return false;
    return shape.box() ? shape.half_mm.x > 0 && shape.half_mm.y > 0 && shape.half_mm.z > 0 &&
                             shape.radius >= 0
                       : shape.radius > 0;
}

bool ValidRecord(const CreatureBodyComponent& r) {
    const auto& key = r.state.key;
    const bool linked = r.link != CreatureLink::None;
    return key.kind == body::BodyKind::Creature && key.id > 0 && key.id < kIdentityLimit &&
           Luminumbra::Props::IsDigest(r.profile_digest) &&
           r.pending.size() <= kMaxCreatureImpulses &&
           static_cast<unsigned>(r.tier) <= static_cast<unsigned>(CreatureBodyTier::Suspended) &&
           static_cast<unsigned>(r.link) <= static_cast<unsigned>(CreatureLink::Possession) &&
           (linked ? r.parent.valid() && r.parent != key : r.parent == body::BodyKey{}) &&
           (r.route_digest != 0 || r.route_cursor == 0) &&
           // Coarse time runs no link, action, impulse or queued edge.
           (r.tier != CreatureBodyTier::Coarse ||
            (!linked && r.pending.empty() && r.state.ledger.queue.empty() && !r.state.action_id)) &&
           body::ValidContinuationState(r.state, r.shapes, r.pending) &&
           std::all_of(r.shapes.shapes.begin(),
                       r.shapes.shapes.begin() + static_cast<std::ptrdiff_t>(r.shapes.count),
                       ValidShape);
}

template<class Codec, class Record>
void TierFields(Codec& codec, Record& r) {
    auto tier = static_cast<std::uint8_t>(r.tier);
    auto link = static_cast<std::uint8_t>(r.link);
    auto injuries = static_cast<std::uint8_t>((r.load.leg_injured ? 1u : 0u) |
                                              (r.load.wing_incapacitated ? 2u : 0u));
    fields::Scalar(codec, tier);
    fields::Scalar(codec, r.outside_ticks);
    fields::Scalar(codec, link);
    fields::Address(codec, r.parent);
    fields::Scalar(codec, r.route_digest);
    fields::Scalar(codec, r.route_cursor);
    fields::Scalar(codec, r.load.gear_g);
    fields::Scalar(codec, r.load.inventory_g);
    fields::Scalar(codec, r.load.supported_g);
    fields::Scalar(codec, injuries);
    if constexpr (std::is_same_v<Codec, binary::Reader>) {
        Require(injuries <= 3);
        r.tier = static_cast<CreatureBodyTier>(tier);
        r.link = static_cast<CreatureLink>(link);
        r.load.leg_injured = (injuries & 1u) != 0;
        r.load.wing_incapacitated = (injuries & 2u) != 0;
    }
}

bool SameAxis(float metres, std::int64_t mm, bool horizontal) {
    const auto shown = horizontal ? CreatureHorizontalMetres(mm)
                                  : static_cast<float>(static_cast<double>(mm) / 1000);
    return metres == shown || CreatureMillimetres(metres) == mm;
}

std::int32_t RoundedSpeed(float metres) {
    return static_cast<std::int32_t>(std::lround(static_cast<double>(metres) * 1000));
}
bool SameSpeed(float metres, std::int32_t mm) {
    return std::isfinite(metres) &&
           std::abs(static_cast<double>(metres) * 1000 - static_cast<double>(mm)) <= 1;
}

using KeyOrder = std::tuple<body::BodyKind, std::uint64_t, std::uint32_t>;
KeyOrder Order(const body::BodyKey& key) {
    return {key.kind, key.id, key.generation};
}
} // namespace

bool operator==(const CreatureBodyComponent& a, const CreatureBodyComponent& b) {
    return a.state == b.state && a.profile_digest == b.profile_digest && a.shapes == b.shapes &&
           a.pending == b.pending && body::operator==(a.load, b.load) && a.tier == b.tier &&
           a.outside_ticks == b.outside_ticks && a.link == b.link && a.parent == b.parent &&
           a.route_digest == b.route_digest && a.route_cursor == b.route_cursor;
}

bool EncodeCreatureBody(const CreatureBodyComponent& record, std::string& output) {
    try {
        std::vector<std::uint8_t> block;
        Require(ValidRecord(record) && body::EncodeState(record.state, block).ok());
        binary::Writer payload;
        fields::Address(payload, record.state.key);
        payload.digest(record.profile_digest);
        fields::WriteBlock(payload, block, body::kMaxStateBytes);
        payload.count(record.shapes.count, body::kSweepShapeBudget);
        for (std::size_t i = 0; i < record.shapes.count; ++i)
            fields::ShapeFields(payload, record.shapes.shapes[i]);
        payload.count(record.pending.size(), kMaxCreatureImpulses);
        for (const auto& impulse : record.pending)
            fields::ImpulseFields(payload, impulse);
        TierFields(payload, record);
        binary::Writer writer;
        writer.put(kCreatureBodyVersion);
        writer.blob(payload.bytes, kMaxCreatureBodyRecordBytes);
        writer.put(body::HashBytes(fields::Bytes(writer.bytes)));
        Require(writer.bytes.size() <= kMaxCreatureBodyRecordBytes);
        output = std::move(writer.bytes);
        return true;
    } catch (const binary::Invalid&) {
        return false;
    }
}

bool DecodeCreatureBody(std::string_view bytes, CreatureBodyComponent& output) {
    try {
        Require(bytes.size() <= kMaxCreatureBodyRecordBytes);
        binary::Reader reader{bytes};
        Require(reader.get<std::uint32_t>() == kCreatureBodyVersion);
        binary::Reader payload{reader.blob(bytes.size())};
        const auto digest = reader.get<std::uint64_t>();
        reader.finish();
        Require(digest ==
                body::HashBytes(fields::Bytes(bytes.substr(0, bytes.size() - sizeof(digest)))));
        CreatureBodyComponent r;
        body::BodyKey key;
        fields::Address(payload, key);
        r.profile_digest = payload.digest();
        Require(
            body::DecodeState(fields::Bytes(payload.blob(body::kMaxStateBytes)), r.state).ok() &&
            key == r.state.key);
        r.shapes.count = payload.count(body::kSweepShapeBudget);
        for (std::size_t i = 0; i < r.shapes.count; ++i)
            fields::ShapeFields(payload, r.shapes.shapes[i]);
        const auto pending = payload.count(kMaxCreatureImpulses);
        for (std::size_t i = 0; i < pending; ++i)
            fields::ImpulseFields(payload, r.pending.emplace_back());
        TierFields(payload, r);
        payload.finish();
        // One record has one spelling, so equal bodies always hash alike.
        std::string canonical;
        Require(EncodeCreatureBody(r, canonical) && canonical == bytes);
        output = std::move(r);
        return true;
    } catch (const binary::Invalid&) {
        return false;
    }
}

std::vector<std::string> CreatureBodyBlocks(std::string_view bytes) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::vector<std::string> blocks;
    for (const char value : bytes) {
        if (blocks.empty() || blocks.back().size() == kCreatureBodyBlockChars)
            blocks.emplace_back().reserve(kCreatureBodyBlockChars);
        const auto raw = static_cast<unsigned char>(value);
        blocks.back().push_back(kDigits[raw >> 4u]);
        blocks.back().push_back(kDigits[raw & 15u]);
    }
    return blocks;
}

bool CreatureBodyBytes(std::span<const std::string> blocks, std::string& output) {
    if (blocks.empty() || blocks.size() > kMaxCreatureBodyBlocks)
        return false;
    const auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    std::string bytes;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const auto& text = blocks[i];
        const bool last = i + 1 == blocks.size();
        if (text.empty() || text.size() % 2 != 0 || text.size() > kCreatureBodyBlockChars ||
            (!last && text.size() != kCreatureBodyBlockChars))
            return false;
        for (std::size_t at = 0; at < text.size(); at += 2) {
            const int high = digit(text[at]), low = digit(text[at + 1]);
            if (high < 0 || low < 0)
                return false;
            bytes.push_back(static_cast<char>(high * 16 + low));
        }
    }
    output = std::move(bytes);
    return true;
}

std::int64_t CreatureMillimetres(float metres) {
    return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000));
}

float CreatureHorizontalMetres(std::int64_t mm) {
    const auto region =
        (mm - (mm < 0 ? coarse_detail::kRegionMm - 1 : 0)) / coarse_detail::kRegionMm;
    return coarse_detail::Metres(mm, static_cast<std::int32_t>(region));
}

const char* CreatureBodyConflict(const entt::registry& registry, entt::entity entity) {
    const auto* body = registry.try_get<CreatureBodyComponent>(entity);
    const auto* controller = registry.try_get<C::CreatureControllerComponent>(entity);
    const bool participating = controller && controller->physics_controlled;
    if (!body)
        // A live legacy avatar is saved as participating even without the component.
        return participating || registry.all_of<C::CreaturePhysicsComponent>(entity)
                   ? "missing creature body continuation"
                   : nullptr;
    if (!participating)
        return "creature body without controller participation";
    const auto* motion = registry.try_get<C::CreatureLocomotionStateComponent>(entity);
    const auto* owner = registry.try_get<C::CreatureRegionComponent>(entity);
    const auto* coarse = registry.try_get<C::CreatureCoarseComponent>(entity);
    const auto* transform = registry.try_get<C::TransformComponent>(entity);
    if (!motion || !owner || !coarse || !transform)
        return "missing creature controller continuation state";
    // The legacy avatar would be a second owner of the same position.
    if (registry.all_of<C::CreaturePhysicsComponent>(entity))
        return "creature body beside a legacy controller";
    const auto& state = body->state;
    if (!ValidRecord(*body))
        return "invalid creature body continuation";
    if (state.key.id != owner->persistent_id)
        return "creature body identity mismatch";
    if ((body->tier == CreatureBodyTier::Full && coarse->tier != C::CreatureTier::Full) ||
        (body->tier == CreatureBodyTier::Coarse && coarse->tier != C::CreatureTier::Coarse))
        return "creature body tier mismatch";
    if (coarse->tier == C::CreatureTier::Coarse &&
        state.position_mm != std::array{coarse->x_mm, coarse->y_mm, coarse->z_mm})
        return "creature body coarse position mismatch";
    if (!SameAxis(transform->position.x, state.position_mm[0], true) ||
        !SameAxis(transform->position.y, state.position_mm[1], false) ||
        !SameAxis(transform->position.z, state.position_mm[2], true))
        return "creature body position mismatch";
    if (!SameSpeed(motion->velocity_x, state.velocity_mm_s[0]) ||
        !SameSpeed(motion->velocity_y, state.velocity_mm_s[1]) ||
        !SameSpeed(motion->velocity_z, state.velocity_mm_s[2]) ||
        motion->grounded != (state.support.kind != body::SupportKind::None))
        return "creature body velocity mismatch";
    return nullptr;
}

const char* CreatureBodyGraphConflict(std::span<const CreatureBodyComponent* const> records,
                                      std::span<const body::BodyKey> owners) {
    std::map<KeyOrder, const CreatureBodyComponent*> known;
    for (const auto* record : records)
        if (!known.emplace(Order(record->state.key), record).second)
            return "duplicate creature body";
    const auto external = [&](const body::BodyKey& key) {
        return std::find(owners.begin(), owners.end(), key) != owners.end();
    };
    std::map<KeyOrder, std::size_t> group_size;
    for (const auto* record : records) {
        for (const auto& impulse : record->pending)
            if (impulse.source.valid() && !known.contains(Order(impulse.source)) &&
                !external(impulse.source))
                return "missing creature impulse source";
        for (const auto& queued : record->state.ledger.queue)
            if (queued.edge.target && queued.edge.target->kind != body::BodyKind::Other &&
                !known.contains(Order(*queued.edge.target)) && !external(*queued.edge.target))
                return "missing creature action target";
        auto root = record->state.key;
        const auto* step = record;
        // Each body has one parent, so a chain longer than a group is a cycle or too deep.
        for (std::size_t depth = 0; step && step->link != CreatureLink::None; ++depth) {
            if (depth == kMaxCreatureGroup)
                return "cyclic or oversized creature body group";
            root = step->parent;
            const auto parent = known.find(Order(root));
            if (parent == known.end() && !external(root))
                return "missing creature body parent";
            step = parent == known.end() ? nullptr : parent->second;
            if (step && step->tier == CreatureBodyTier::Coarse)
                return "linked creature body in coarse simulation";
        }
        if (++group_size[Order(root)] > kMaxCreatureGroup)
            return "cyclic or oversized creature body group";
    }
    return nullptr;
}

bool AdoptCreatureBody(entt::registry& registry,
                       entt::entity entity,
                       const CreatureBodySeed& seed,
                       std::string& error) {
    const auto* controller = registry.try_get<C::CreatureControllerComponent>(entity);
    const auto* motion = registry.try_get<C::CreatureLocomotionStateComponent>(entity);
    const auto* owner = registry.try_get<C::CreatureRegionComponent>(entity);
    const auto* coarse = registry.try_get<C::CreatureCoarseComponent>(entity);
    const auto* transform = registry.try_get<C::TransformComponent>(entity);
    const auto* creature = registry.try_get<C::CreatureComponent>(entity);
    if (!controller || !controller->physics_controlled || !motion || !owner || !coarse ||
        !transform || !creature || registry.all_of<CreatureBodyComponent>(entity)) {
        error = "Creature does not take part in body control.";
        return false;
    }
    const std::array speed{motion->velocity_x, motion->velocity_y, motion->velocity_z};
    // Above any profile speed, and far below the point where the conversion overflows.
    constexpr float kSpeedLimit = 1000.0f;
    const auto normal = [](float value) {
        return value >= 0 && value <= 1;
    };
    if (!std::all_of(
            speed.begin(), speed.end(), [](float v) { return std::abs(v) <= kSpeedLimit; }) ||
        !normal(creature->stamina) || !normal(creature->energy)) {
        error = "Creature motion or needs are out of range.";
        return false;
    }
    CreatureBodyComponent body;
    body.profile_digest = seed.profile_digest;
    body.shapes = seed.shapes;
    body.tier =
        coarse->tier == C::CreatureTier::Full ? CreatureBodyTier::Full : CreatureBodyTier::Coarse;
    auto& state = body.state;
    state.key = {body::BodyKind::Creature, owner->persistent_id, seed.generation};
    state.tick = seed.tick;
    state.position_mm = body.tier == CreatureBodyTier::Full
                            ? std::array{CreatureMillimetres(transform->position.x),
                                         CreatureMillimetres(transform->position.y),
                                         CreatureMillimetres(transform->position.z)}
                            : std::array{coarse->x_mm, coarse->y_mm, coarse->z_mm};
    for (std::size_t axis = 0; axis < speed.size(); ++axis)
        state.velocity_mm_s[axis] = RoundedSpeed(speed[axis]);
    state.yaw = seed.yaw;
    if (motion->grounded)
        state.support = seed.support;
    state.stamina = static_cast<std::uint16_t>(std::lround(creature->stamina * 10000));
    state.energy = static_cast<std::uint16_t>(std::lround(creature->energy * 10000));
    registry.emplace<CreatureBodyComponent>(entity, std::move(body));
    if (const char* conflict = CreatureBodyConflict(registry, entity)) {
        registry.remove<CreatureBodyComponent>(entity);
        error = conflict;
        return false;
    }
    return true;
}
} // namespace luminumbra::ai
