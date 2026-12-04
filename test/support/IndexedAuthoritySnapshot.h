#pragma once

#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/WorldStreamingState.h"

namespace Luminumbra::TestSupport {

// Explicit checkpoints of test sessions; regional sessions require an indexed save at
// GetWorldSaveDir(). Legacy sessions retain their streamed snapshot contract.
// Residency is not authority: a save can release parked owners and a load can stream them.
// Reuse the shipping reader's live > parked > durable precedence and input validation.
// The fixture's authority-region inventory bounds this pass; never call it on a tick path.
inline void CaptureIndexedAuthority(world::GameSession& session, WorldStreamingState& state) {
    auto* system = session.GetWorldSystem();
    system->quiesce_streaming_jobs_for_save();
    if (!session.ActiveRegionsEnabled()) {
        for (const auto& chunk : system->snapshot_streamed_chunks()) {
            state.insert_chunk(chunk);
        }
        return;
    }
    Persistence::RegionDigestOperation operation(session.GetWorldSaveDir(), true);
    for (const auto& [rx, rz] : system->authority_region_keys()) {
        const auto prepared = operation.prepare({rx, rz}, system->region_digest_inputs(rx, rz));
        for (const auto& chunk : prepared.chunks) {
            state.insert_chunk(chunk);
        }
    }
}

} // namespace Luminumbra::TestSupport
