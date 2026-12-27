// Brings a body back to its feet somewhere else in the world it already lives in.
#include "../animation/RigCompanion.h"
#include "../body/BodyContinuation.h"
#include "../core/Log.h"
#include "../game/BipedRoster.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "GameSession.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
constexpr float kSpawnEye = 1.8f * 0.95f; // a spawn anchor is this far above the feet
constexpr float kWadeM = 0.5f;            // nobody returns into deeper water
constexpr std::int64_t kGroundMm = 2'000; // the ground is at most this far below the feet
constexpr float kFeetM = 0.5f;            // a look down starts this far above the feet

// Nothing when the water is not known yet. The answer does not depend on which water is loaded.
std::optional<bool> TooDeep(const Systems::SHIELD_WorldSystem& world, const Vec3& feet) {
    if (!Systems::SHIELD_WorldSystem::ValidWaterPosition(feet.x, feet.z))
        return std::nullopt;
    if (const auto live = world.ResidentWaterAt(feet.x, feet.z))
        return live->wet() && static_cast<double>(live->level_mm) / 1000.0 > feet.y + kWadeM;
    if (!world.LakesReadyAt(feet.x, feet.z))
        return std::nullopt;
    const float level = world.WaterLevelAt(feet.x, feet.z);
    const float bed = world.GetTerrainHeightAt(feet.x, feet.z);
    if (!std::isfinite(level) || !std::isfinite(bed))
        return std::nullopt;
    return level > bed && level > feet.y + kWadeM;
}

// How a session without a saved plan admits a new body: from the policy the body moves by.
std::shared_ptr<const body::ContinuationPlan>
PlanOf(const GameSession::BodyParticipant& participant, const body::BodyState& state) {
    if (!participant.biped)
        return nullptr;
    body::ContinuationPlan plan;
    plan.player = participant.key;
    plan.profile = participant.biped->profile;
    plan.standing = participant.biped->stances.sets[0];
    plan.motion = participant.biped->motion;
    plan.policy_epoch = 1;
    plan.join_epoch = state.session_epoch;
    plan.item_digest = body::Sha256Hex("none");
    plan.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    return std::make_shared<const body::ContinuationPlan>(std::move(plan));
}
} // namespace

bool GameSession::GroundTakesObjects(const std::array<std::int64_t, 3>& at_mm) const {
    GroundObject probe;
    probe.id = probe.type = 1;
    probe.x_mm = at_mm[0];
    probe.y_mm = at_mm[1];
    probe.z_mm = at_mm[2];
    return m_activeRegionsEnabled && m_worldSystem && !m_regionFault &&
           GroundObjectStore::valid(probe) &&
           m_activeRegionLedger.can_activate(GroundObjectStore::region_of(probe));
}

bool GameSession::ReturnBody(const body::BodyKey& key,
                             std::span<const std::array<std::int32_t, 3>> feet_mm,
                             const std::function<bool(const std::array<std::int64_t, 3>&)>& fits) {
    auto* const entry = m_bodyRoster.Find(key);
    if (!entry)
        return false;
    const auto* participant = FindBodyParticipant(key);
    auto saved = m_continuationOptions.body_plan;
    if (!saved) {
        if (participant)
            saved = PlanOf(*participant, entry->ledger.state());
    }
    // A body without a biped profile has no stance to prove, so it gets up where it lies.
    if (!saved || !m_worldSystem)
        return true;
    const auto& current = *saved;
    std::string error;
    for (const auto& feet : feet_mm) {
        auto plan = current;
        plan.player = key;
        plan.avatars.clear();
        plan.join_epoch = entry->ledger.state().session_epoch;
        plan.host_checks_scene = false;
        const Vec3 anchor(static_cast<float>(feet[0]) * 0.001f,
                          static_cast<float>(feet[1]) * 0.001f + kSpawnEye,
                          static_cast<float>(feet[2]) * 0.001f);
        body::RestoredBodies stand;
        if (!AdmitBodySpawnAt(std::move(plan), anchor, true, stand, error) ||
            stand.roster.size() != 1)
            continue;
        const auto& before = entry->ledger.state();
        auto& moved = stand.roster.entries().front();
        auto state = moved.ledger.state();
        state.tick = before.tick;
        state.control_epoch = before.control_epoch;
        state.rng_ordinal = before.rng_ordinal;
        state.ledger = entry->ledger.DiscardInput();
        const auto place =
            Vec3(static_cast<float>(static_cast<double>(state.position_mm[0]) / 1000.0),
                 static_cast<float>(static_cast<double>(state.position_mm[1]) / 1000.0),
                 static_cast<float>(static_cast<double>(state.position_mm[2]) / 1000.0));
        if ((fits && !fits(state.position_mm)) || TooDeep(*m_worldSystem, place).value_or(true))
            continue;
        const auto ground = GroundBelowMm(
            {state.position_mm[0], state.position_mm[1] + kGroundMm / 2, state.position_mm[2]});
        const bool on_ground = ground && std::abs(*ground - state.position_mm[1]) <= kGroundMm;
        if (!on_ground && !(m_physicsSystem &&
                            m_physicsSystem->world_blocks(
                                place + Vec3(0.0f, kFeetM, 0.0f),
                                place - Vec3(0.0f, static_cast<float>(kGroundMm) / 1000.0f, 0.0f))))
            continue;
        // Keep ownership of the item, with no pending release or charge. Check the
        // standing volumes at the destination, including the actual grip.
        const auto held = std::ranges::find_if(
            m_bodyCustody, [&](const auto& item) { return item.object.parent == key; });
        body::PostureRequest posture{};
        if (held != m_bodyCustody.end()) {
            if (!participant || !participant->biped || !participant->biped->arms)
                return false;
            const auto& solids = participant->biped->arms->carry.solids;
            posture.carried = {solids.shapes.data(), solids.count};
            if (!body::BodyHands::Write(
                    *current.profile,
                    {.object = held->object.key, .grab = body::kHeldBeforeFirstPress},
                    state))
                return false;
        }
        body::WorkBudget work;
        body::BodyPosture pose;
        if (participant && participant->biped &&
            body::AdvancePosture(participant->biped->stances,
                                 {1, 1},
                                 {},
                                 posture,
                                 pose,
                                 state,
                                 moved.shapes,
                                 {},
                                 work) != body::SweepFault::None)
            return false;
        moved.host_slot = entry->host_slot;
        moved.ledger = body::IntentLedger(state, entry->ledger.verb_support());
        moved.profile = entry->profile;
        auto group = m_bodyRoster;
        *group.Find(key) = moved;
        const auto scene = std::make_unique<body::CandidateSet>();
        constexpr std::int64_t kCheckMarginMm = 100;
        if (!SampleBodyScene(
                body::PathBoxOf(state, moved.shapes, kCheckMarginMm), place, *scene, work) ||
            !body::CheckBodyScene(current, group, key, scene->view(), error))
            continue;
        if (held != m_bodyCustody.end()) {
            const auto& grip = participant->biped->arms->carry;
            held->object.pose = body::GripPose(grip, body::GripOffset(grip, {}), state);
            held->object.velocity_mm_s = {};
        }
        *entry = std::move(moved);
        return true;
    }
    LUMINUMBRA_CORE_WARN("Body {} finds no free place to return to yet. {}", key.id, error);
    return false;
}

} // namespace Luminumbra::world
