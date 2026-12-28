#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace luminumbra::body;
namespace P = Luminumbra::Persistence;
namespace W = Luminumbra::World;
using Scalar = W::PhysicsOwnerState;

BodyContinuation Sample(ControllerKind kind) {
    BodyContinuation value;
    value.identity = "0123456789abcdef";
    value.kind = kind;
    value.state.key = {BodyKind::Avatar, 17, 7};
    value.shapes.count = 1;
    value.shapes.shapes[0] = {0, 0, {0, 150, 0}, {0, 1650, 0}, 150};
    return value;
}

void Put(std::span<std::uint8_t> bytes,
         std::size_t offset,
         std::uint64_t word,
         unsigned width = 4) {
    for (unsigned i = 0; i < width; ++i)
        bytes[offset + i] = static_cast<std::uint8_t>(word >> (i * 8));
}

// Independent LE vectors. The empty state is exactly 192 bytes including its
// wire tag. Freeze both precision tags, both kinds and the trailing checksum.
std::vector<std::uint8_t> Frozen(bool wide, bool avatar) {
    std::vector<std::uint8_t> bytes(331);
    Put(bytes, 0, wide ? 0x10004u : 4u);
    Put(bytes, 4, 315);
    bytes[8] = avatar ? 1 : 2;
    for (auto offset : {13u, 47u}) {
        bytes[offset] = 1;
        bytes[offset + 1] = 17;
        bytes[offset + 9] = 7;
    }
    std::string_view identity = "0123456789abcdef";
    std::copy(identity.begin(), identity.end(), bytes.begin() + 26);
    bytes[42] = 192;
    bytes[46] = 1;
    bytes[238] = 1;
    bytes[253] = 150;
    Put(bytes, 277, 1650);
    bytes[293] = 150;
    Put(bytes,
        323,
        wide ? (avatar ? 0x2585d9037024c72bULL : 0x542577c20dcf1ddaULL)
             : (avatar ? 0xd5865d29d112b3a4ULL : 0x0f35e8aa9f784ee1ULL),
        8);
    return bytes;
}

TEST(PlayerBodyContinuation, OrientedBoxScalar) {
    auto input = Sample(ControllerKind::Avatar);
    auto& box = input.shapes.shapes[0];
    box.a = box.b = {25, 350, 0};
    box.radius = 0;
    box.half_mm = {300, 25, 125};
    box.orientation = {0, 0, 707107, 707107};
    Scalar state;
    const auto version = Scalar::ControllerVersion(true);
    ASSERT_TRUE(EncodeContinuation(input, version, state.bytes, state.size));
    EXPECT_EQ(state.size, 371u);
    BodyContinuation restored;
    ASSERT_TRUE(DecodeContinuation(std::span(state.bytes).first(state.size), version, restored));
    EXPECT_EQ(restored, input);
    box.orientation.w = 0;
    EXPECT_FALSE(EncodeContinuation(input, version, state.bytes, state.size));
    box.orientation = {};
    box.half_mm.x = 0;
    EXPECT_FALSE(EncodeContinuation(input, version, state.bytes, state.size));
}

// A held item with a serial keeps it, and its cell, through the saved body record. The
// record for an ordinary held item keeps its plain layout and its own flag value.
TEST(PlayerBodyContinuation, HeldItemKeepsSerialAndCellCharge) {
    auto input = Sample(ControllerKind::Player);
    HeldContinuation held;
    held.object.key = {BodyKind::Other, 47, 1};
    held.object.parent = input.state.key;
    held.object.grip = {0, {}, 2000, 80000000};
    held.object.type = 7;
    Luminumbra::world::GroundObject ground;
    ground.id = 47;
    ground.type = 7;
    ground.x_mm = 150;
    ground.y_mm = 1350;
    ground.z_mm = 600;
    ground.spawn_tick = 1;
    ground.despawn_after = 900;
    held.retained = ground;
    input.held = held;
    const auto version = Scalar::ControllerVersion(true);

    Scalar plain;
    ASSERT_TRUE(EncodeContinuation(input, version, plain.bytes, plain.size));
    BodyContinuation restored;
    ASSERT_TRUE(DecodeContinuation(std::span(plain.bytes).first(plain.size), version, restored));
    EXPECT_EQ(restored, input);

    if (!input.held || !input.held->retained) {
        FAIL() << "missing held retained state";
        return;
    }
    auto& state = input.held->retained->state;
    state.condition = 80;
    state.tool_serial = 0x0102030405060708ULL;
    state.cell = {.serial = 0x1112131415161718ULL,
                  .charge = 0x2122,
                  .progress = 0x3132,
                  .damaged = 1,
                  .last_turn_plus_one = 0x0041424344454648ULL};
    Scalar marked;
    ASSERT_TRUE(EncodeContinuation(input, version, marked.bytes, marked.size));
    constexpr std::size_t kExtension = 8 + 8 + 2 + 2 + 1 + 8;
    ASSERT_EQ(marked.size, plain.size + kExtension);
    ASSERT_TRUE(DecodeContinuation(std::span(marked.bytes).first(marked.size), version, restored));
    EXPECT_EQ(restored, input);
    if (!restored.held || !restored.held->retained) {
        FAIL() << "missing restored held retained state";
        return;
    }
    EXPECT_EQ(restored.held->retained->state.cell.charge, 0x2122);

    // The extension is announced only by the held flag; a plain held item (flag 1) and a body
    // with no held item (flag 0) gain no bytes.
    auto none = input;
    none.held.reset();
    Scalar empty;
    ASSERT_TRUE(EncodeContinuation(none, version, empty.bytes, empty.size));
    EXPECT_LT(empty.size, plain.size);

    // The flag is the first byte after the common prefix that differs, past the length word.
    std::size_t flag = 8;
    while (plain.bytes[flag] == marked.bytes[flag])
        ++flag;
    ASSERT_EQ(plain.bytes[flag], 1);
    ASSERT_EQ(marked.bytes[flag], 2);
    const auto sealed = [&](Scalar bytes) {
        Put(bytes.bytes,
            bytes.size - 8,
            HashBytes(std::span(bytes.bytes).first(bytes.size - 8)),
            8);
        return DecodeContinuation(std::span(bytes.bytes).first(bytes.size), version, restored);
    };
    ASSERT_TRUE(sealed(marked));
    const auto first = marked.size - 8 - kExtension;
    {
        Scalar bad = marked;
        bad.bytes[flag] = 1;
        EXPECT_FALSE(sealed(bad)) << "extension bytes under the plain flag";
        bad = marked;
        bad.bytes[flag] = 3;
        EXPECT_FALSE(sealed(bad)) << "unknown flag";
        bad = marked;
        std::fill(bad.bytes.begin() + first, bad.bytes.begin() + first + kExtension, 0);
        EXPECT_FALSE(sealed(bad)) << "all-zero extension is a second spelling of a plain item";
        bad = marked;
        std::copy(bad.bytes.begin() + first + 8,
                  bad.bytes.begin() + first + 16,
                  bad.bytes.begin() + first);
        EXPECT_FALSE(sealed(bad)) << "tool and cell sharing one serial";
        bad = marked;
        bad.bytes[first + 20] = 2;
        EXPECT_FALSE(sealed(bad)) << "damaged flag out of range";
        bad = marked;
        std::fill(bad.bytes.begin() + first + 8, bad.bytes.begin() + first + 16, 0);
        EXPECT_FALSE(sealed(bad)) << "charge with no cell serial";
    }
    // A tampered byte under an unchanged digest is refused as well.
    Scalar torn = marked;
    torn.bytes[first + 16] ^= 1;
    EXPECT_FALSE(DecodeContinuation(std::span(torn.bytes).first(torn.size), version, restored));
}

TEST(PlayerBodyContinuation, Scalars) {
    static_assert(Scalar::kControllerVersion == 4 && Scalar::kLegacyControllerVersion == 1);
    static_assert(P::WorldSaveService::kTerrainGenerationRevision == 1 &&
                  P::WorldSaveService::kContainerVersion == 2 &&
                  P::WorldSaveService::kIndexedMetadataVersion == 3);
    const auto version = Scalar::ControllerVersion(true);
    ASSERT_EQ(version, Scalar::ControllerVersion(false) + 3);
    for (auto kind : {ControllerKind::Player, ControllerKind::Avatar}) {
        auto input = Sample(kind);
        Scalar state;
        ASSERT_TRUE(EncodeContinuation(input, version, state.bytes, state.size));
        const auto bytes = std::span(state.bytes).first(state.size);
        EXPECT_EQ(std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
                  Frozen(version > Scalar::kControllerVersion, kind == ControllerKind::Avatar));
        BodyContinuation actual;
        W::ControllerDescriptor descriptor;
        ASSERT_TRUE(W::DescribeController(state, descriptor, &actual));
        EXPECT_EQ(actual, input);
        EXPECT_EQ(descriptor.kind, static_cast<std::uint32_t>(kind));

        EXPECT_EQ(descriptor.frozen_body, UINT32_MAX);
        EXPECT_TRUE(descriptor.biped);
        EXPECT_NE(bytes[4], descriptor.kind) << "legacy kind offset";
        EXPECT_NE(bytes[20], descriptor.frozen_body) << "legacy frozen offset";
        for (auto offset : {2u, 4u, 8u, 22u, 42u, 323u}) {
            SCOPED_TRACE(offset);
            Scalar bad = state;
            bad.bytes[offset] ^= 0x80;
            if (offset == 2)
                bad.bytes[offset] = state.bytes[offset] ^ 1u;
            if (offset != 323)
                Put(bad.bytes, 323, HashBytes(std::span(bad.bytes).first(323)), 8);
            EXPECT_FALSE(W::ValidatePhysicsOwner(bad))
                << "precision/size/kind/generation/canonical size/digest";
            EXPECT_FALSE(W::DescribeController(bad, descriptor, &actual));

            EXPECT_EQ(actual, input);
        }
        for (const auto tag : {Scalar::ControllerVersion(false), version - 1, version + 1}) {
            Scalar unsupported = state;
            Put(unsupported.bytes, 0, tag);
            Put(unsupported.bytes, 323, HashBytes(std::span(unsupported.bytes).first(323)), 8);
            EXPECT_FALSE(W::ValidatePhysicsOwner(unsupported)) << "unsupported exact import";
        }
        state.size = Scalar::kMaxBytes + 1;
        EXPECT_FALSE(W::ValidatePhysicsOwner(state)) << "64 KiB + 1";
    }

    auto avatar = Sample(ControllerKind::Avatar);
    avatar.state.position_mm[0] = -1234567;
    avatar.state.velocity_mm_s[2] = -1701;
    avatar.state.yaw = 23040;
    W::PlayerAvatarOwnerState wrapper;
    wrapper.avatar = W::ProjectBodyAvatar(0, avatar.state);
    ASSERT_TRUE(EncodeContinuation(avatar, version, wrapper.physics.bytes, wrapper.physics.size));
    std::vector<std::uint8_t> bytes(W::kMaxAvatarOwnerBytes);
    std::size_t size = 0;
    ASSERT_TRUE(W::EncodeAvatarOwner(wrapper, bytes, size));
    ASSERT_EQ(size, 40u + wrapper.physics.size);
    bytes.resize(size);
    W::PlayerAvatarOwnerState restored;
    ASSERT_TRUE(W::DecodeAvatarOwner(bytes, restored));
    for (auto offset : {4u, 8u, 12u, 16u, 20u, 24u, 28u, 32u, 36u}) {
        SCOPED_TRACE(offset);
        bytes[offset] ^= 1;
        EXPECT_FALSE(W::DecodeAvatarOwner(bytes, restored)) << "wrapper float projection or length";

        EXPECT_EQ(restored.physics.bytes, wrapper.physics.bytes);
        bytes[offset] ^= 1;
    }
    auto local = Sample(ControllerKind::Player);
    local.state.key.id = 18;
    local.state.modules.push_back({1, 1, std::vector<std::uint8_t>(4096 - 192 - 6)});
    P::OwnerContinuation record;
    EXPECT_EQ(record.version, 2u);
    record.player.emplace();
    auto& scalar = record.player->state;
    ASSERT_TRUE(EncodeContinuation(local, version, scalar.bytes, scalar.size));
    auto previous = scalar;
    local.state.modules.front().bytes.push_back(0);
    EXPECT_FALSE(EncodeContinuation(local, version, scalar.bytes, scalar.size)) << "4096 + 1";
    EXPECT_EQ(scalar.bytes, previous.bytes);
    EXPECT_EQ(scalar.size, previous.size);
    record.preset_identity = local.identity;
    record.avatars.push_back(wrapper);
    record.anchor = wrapper.avatar.position;
    record.slot_count = 2;
    record.free_slots = {1, 0};
    std::string encoded;
    ASSERT_TRUE(P::EncodeOwnerContinuation(record, encoded));
    P::OwnerContinuation copy;
    ASSERT_TRUE(P::DecodeOwnerContinuation(encoded, copy));
    EXPECT_EQ(record.free_slots, copy.free_slots);
    auto padded = encoded;
    padded.resize(P::kOwnerContinuationRecordBytes, ' ');
    EXPECT_TRUE(P::DecodeOwnerContinuation(padded, copy));
    padded.push_back(' ');
    EXPECT_FALSE(P::DecodeOwnerContinuation(padded, copy)) << "1536 KiB + 1";
    std::string unchanged = "prior";
    record.free_slots = {0, 0};
    EXPECT_FALSE(P::EncodeOwnerContinuation(record, unchanged));
    record.free_slots = {0};
    EXPECT_FALSE(P::EncodeOwnerContinuation(record, unchanged));
    record.free_slots = {1, 0};
    EXPECT_EQ(unchanged, "prior");

    // A headless host has no local player. Its first avatar names the shared
    // body group, and every other rule still holds.
    record.player.reset();
    const auto add = [&](std::uint64_t id, const char* identity) {
        auto body = Sample(ControllerKind::Avatar);
        body.state.key.id = id;
        body.identity = identity;
        body.player_id = static_cast<std::uint32_t>(record.avatars.size());
        W::PlayerAvatarOwnerState owner;
        owner.avatar = W::ProjectBodyAvatar(body.player_id, body.state);
        EXPECT_TRUE(EncodeContinuation(body, version, owner.physics.bytes, owner.physics.size));
        record.avatars.push_back(owner);
    };
    add(19, "0123456789abcdef");
    ASSERT_TRUE(P::EncodeOwnerContinuation(record, encoded));
    ASSERT_TRUE(P::DecodeOwnerContinuation(encoded, copy));
    EXPECT_FALSE(copy.player.has_value());
    EXPECT_EQ(copy.avatars.size(), 2u);
    std::string again;
    ASSERT_TRUE(P::EncodeOwnerContinuation(copy, again));
    EXPECT_EQ(again, encoded);
    const auto headless = record;
    const auto refused = [&](const char* reason) {
        EXPECT_FALSE(P::EncodeOwnerContinuation(record, unchanged)) << reason;
        EXPECT_EQ(unchanged, "prior") << reason;
        record = headless;
    };
    record.version = 1;
    refused("common body in a version 1 record");
    record.simulation_tick = 1;
    refused("body saved at another tick");
    std::swap(record.avatars.front(), record.avatars.back());
    record.anchor = record.avatars.front().avatar.position;
    refused("avatars out of order");
    record.avatars.pop_back();
    add(17, "0123456789abcdef");
    refused("two owners of one body");
    record.avatars.pop_back();
    add(19, "fedcba9876543210");
    refused("body of another group");

    // Account for the wrapper, including a final player after 15 large records.
    P::OwnerContinuation budget;
    budget.avatars.resize(15);
    for (auto& owner : budget.avatars)
        owner.physics.size = Scalar::kMaxBytes;
    auto& player_bytes = budget.player.emplace().state.size;
    player_bytes = Scalar::kMaxBytes - 15 * 40;
    EXPECT_TRUE(budget.FitsPayloadBudget());
    ++player_bytes;
    EXPECT_FALSE(budget.FitsPayloadBudget()) << "1 MiB + 1";

    EXPECT_FALSE(P::EncodeOwnerContinuation(budget, unchanged));
    EXPECT_EQ(unchanged, "prior");
}

TEST(PlayerBodyContinuation, Projection) {
    using Values = luminumbra::core::SimulationIdentityValues;
    static_assert(Values::kAuthorityRulesRevision == 27);
    Values values;
    const auto live = values.ComputeIdentity();
    const std::string a(64, 'a'), b(64, 'b');
    Values::BodyPins pins{Scalar::ControllerVersion(true), 1, a, a, a, a};
    const auto body = values.ComputeBodyIdentity(pins);
    ASSERT_EQ(body.size(), 16u);
    EXPECT_NE(live, body);
    for (auto* field : {&pins.profile, &pins.rig, &pins.items, &pins.modules}) {
        *field = b;
        EXPECT_NE(body, values.ComputeBodyIdentity(pins));
        *field = a;
    }
    ++pins.policy_epoch;
    EXPECT_NE(body, values.ComputeBodyIdentity(pins));
    --pins.policy_epoch;
    pins.controller_version ^= 1u << 16;
    EXPECT_NE(body, values.ComputeBodyIdentity(pins));
    EXPECT_EQ(live, values.ComputeIdentity());
}
} // namespace
