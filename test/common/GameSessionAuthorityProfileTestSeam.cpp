// Test-only link seam for the partial GameSession authority profiles.
//
// GameSession.h declares the AuthorityProfileTestOnly constructor but src/ never defines
// it. This file is its only definition and is listed only in test/CMakeLists.txt, so
// production binaries cannot link a partial authority profile.
#include "luminumbra_common/world/GameSession.h"

namespace Luminumbra::world {

GameSession::GameSession(const AuthorityProfileOptions& authority_profile,
                         AuthorityProfileTestOnly /*test_only*/)
    : GameSession(authority_profile, AuthorityProfileTag{}) {}

void GameSession::RebuildFoliageEachTickForTesting() {
    m_rebuildFoliageEachTick = true;
}

} // namespace Luminumbra::world
