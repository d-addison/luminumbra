#pragma once

#include "IAudioManager.h"
#include <memory>

namespace Luminumbra::Client {

class MiniaudioManager;

// Factory function to create the default audio manager
std::unique_ptr<IAudioManager> CreateAudioManager(const std::string& root_path);

// Places the manager's sounds with terrain, head filters and traced reverb. Call before
// Init. Without a readable acoustic material table, sounds are panned.
void UseTerrainAcoustics(MiniaudioManager& manager, const std::string& root_path);

} // namespace Luminumbra::Client
