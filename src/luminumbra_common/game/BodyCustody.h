#pragma once

#include "body/HeldMotion.h"
#include "game/ItemCatalogue.h"
#include "world/GroundObjectStore.h"

#include <map>
#include <utility>

namespace luminumbra::game {

struct CustodyInputs : body::CarryInputs {
    const ItemCatalogue& catalogue;
    std::size_t notification_bytes = 0;
};

// Retain the complete persistent record while its writer is suspended.
// A downed proxy has no record in either store.
struct BodyCustody : body::CarryGraph {
    Luminumbra::world::GroundObjectStore ground;
    std::map<std::uint64_t, Luminumbra::world::GroundObject> retained;
};

// Only the game selects this adapter. All storage operations target a copy,
// including the ground store's spatial index and notification reservation.
[[nodiscard]] inline body::BodyStepResult StepCustody(body::BodyRegistry& registry,
                                                      std::uint64_t tick,
                                                      const CustodyInputs& inputs,
                                                      BodyCustody& custody,
                                                      body::CustodyReport& report) {
    auto scratch = custody;
    std::size_t suspended = 0;
    for (const auto& item : scratch.objects)
        if (item.type && (item.parent.valid() || item.in_flight))
            ++suspended;
    if (suspended != scratch.retained.size()) {
        report = {};
        body::BodyStepResult failure;
        failure.tick = tick;
        failure.status = body::StepStatus::Refused;
        failure.reason = body::RefusalReason::Sweep;
        failure.fault = body::SweepFault::BadShape;
        return failure;
    }
    body::CarryStorage storage;
    storage.locate = [&](body::CarryObject& item) {
        const auto id = item.key.id;
        const auto* record = scratch.ground.find(id);
        const auto found = scratch.retained.find(id);
        if (!inputs.catalogue.FindByType(item.type))
            return false;
        if (item.parent.valid() || item.in_flight) {
            if (record || found == scratch.retained.end())
                return false;
            record = &found->second;
        } else {
            if (!record || found != scratch.retained.end())
                return false;
            item.pose.position_mm = {record->x_mm, record->y_mm, record->z_mm};
        }
        return record->id == id && record->type == item.type &&
               Luminumbra::world::GroundObjectStore::valid(*record);
    };
    storage.claim = [&](const body::CarryObject& item) {
        const auto id = item.key.id;
        const auto* record = scratch.ground.find(id);
        if (!record || !scratch.retained.emplace(id, *record).second)
            return false;
        if (scratch.ground.erase(id))
            return true;
        scratch.retained.erase(id);
        return false;
    };
    storage.place = [&](const body::CarryObject& item, const body::SweepPose& pose) {
        const auto found = scratch.retained.find(item.key.id);
        if (found == scratch.retained.end())
            return false;
        auto record = found->second;
        record.x_mm = pose.position_mm[0];
        record.y_mm = pose.position_mm[1];
        record.z_mm = pose.position_mm[2];
        record.flags |= Luminumbra::world::GroundObject::kSettled;
        if (!scratch.ground.insert(record, inputs.notification_bytes))
            return false;
        scratch.retained.erase(found);
        return true;
    };
    auto result = body::StepCarriers(registry, tick, inputs, scratch, storage, report);
    if (result.status == body::StepStatus::Published)
        custody = std::move(scratch);
    return result;
}

} // namespace luminumbra::game
