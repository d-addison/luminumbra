// Brings a body back to its feet somewhere else in the world it already lives in.
#include "../body/BodyContinuation.h"
#include "../core/Log.h"
#include "../systems/PhysicsSystem.h"
#include "GameSession.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
constexpr float kSpawnEye = 1.8f * 0.95f; // a spawn anchor is this far above the feet
constexpr float kWadeM = 0.5f;            // nobody returns into deeper water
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
                             std::span<const std::array<std::int32_t, 3>> feet_mm) {
    auto* const entry = m_bodyRoster.Find(key);
    if (!entry)
        return false;
    // Without a plan the session cannot prove a place, so the body gets up where it lies.
    if (!m_continuationOptions.body_plan)
        return true;
    const auto& current = *m_continuationOptions.body_plan;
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
        auto state = entry->ledger.state();
        state.position_mm = stand.roster.entries().front().ledger.state().position_mm;
        const auto place =
            Vec3(static_cast<float>(static_cast<double>(state.position_mm[0]) / 1000.0),
                 static_cast<float>(static_cast<double>(state.position_mm[1]) / 1000.0),
                 static_cast<float>(static_cast<double>(state.position_mm[2]) / 1000.0));
        if (const auto* medium = BodyMediumView(); medium && medium->count != 0) {
            const auto& water = medium->samples[0].water;
            if (water.status == body::FieldStatus::Present && water.level > place.y + kWadeM)
                continue;
        }
        state.velocity_mm_s = {};
        state.position_residual = {};
        state.support = {};
        body::BodyEntry moved(state, entry->shapes);
        moved.ledger = body::IntentLedger(state, entry->ledger.verb_support());
        moved.profile = entry->profile;
        if (!std::ranges::all_of(entry->ledger.pending_commands(), [&](const auto& pending) {
                return moved.ledger.Admit(pending.second).status == body::AdmitStatus::Accepted;
            }))
            continue;
        auto group = m_bodyRoster;
        *group.Find(key) = moved;
        const auto scene = std::make_unique<body::CandidateSet>();
        body::WorkBudget work;
        constexpr std::int64_t kCheckMarginMm = 100;
        if (!SampleBodyScene(
                body::PathBoxOf(state, moved.shapes, kCheckMarginMm), place, *scene, work) ||
            !body::CheckBodyScene(current, group, key, scene->view(), error))
            continue;
        *entry = std::move(moved);
        return true;
    }
    LUMINUMBRA_CORE_WARN("Body {} finds no free place to return to yet. {}", key.id, error);
    return false;
}

} // namespace Luminumbra::world
