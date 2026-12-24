#include "audio/AudioManagerFactory.h"

#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticSpatializer.h"
#include "audio/AcousticTerrain.h"
#include "audio/AcousticWorldLink.h"
#include "audio/IAudioManager.h"
#include "audio/MiniaudioManager.h" // Include concrete implementations
#include "core/FilesystemPath.h"
#include "core/Log.h"
// #include "audio/FMODManager.h"

#include <exception>
#include <filesystem>

namespace Luminumbra::Client {

void UseTerrainAcoustics(MiniaudioManager& manager, const std::string& root_path) {
    const auto link = std::make_shared<Audio::AcousticWorldLink>();
    manager.UseSpatializer(
        [link, root_path]() -> std::unique_ptr<Audio::ISpatializer> {
            try {
                const auto table = Audio::AcousticMaterialTable::LoadFile(
                    std::filesystem::path(root_path) / "data/audio/acoustic_materials.json");
                Audio::AcousticSpatializerConfig config;
                config.steam.hrtf = Filesystem::ExecutablePath("").parent_path() / "steam-audio" /
                                    "sadie_ii_d1_48k.sofa";
                return std::make_unique<Audio::AcousticSpatializer>(
                    Audio::AcousticWorldLink::Terrain(link),
                    Audio::MakeAcousticSurfaces(table),
                    config);
            } catch (const std::exception& error) {
                LUMINUMBRA_CORE_WARN("Sounds are only panned: {}", error.what());
                return nullptr; // The mixer then pans.
            }
        },
        [link](const std::weak_ptr<const Systems::SHIELD_WorldSystem>& world) {
            const auto alive = world.lock();
            if (!alive)
                link->Detach();
            else if (!link->AttachedTo(world))
                link->Attach(world, std::make_unique<Audio::AcousticTerrain>(*alive));
        });
}

std::unique_ptr<IAudioManager> CreateAudioManager(const std::string& root_path) {
// In a real scenario, this would come from a config file or build definition
#if defined(USE_FMOD_AUDIO)
    // If you were using FMOD, you'd pass the path here too
    return std::make_unique<FMODManager>(root_path);
#else
    // Pass the received root_path to the manager's constructor
    auto manager = std::make_unique<MiniaudioManager>(root_path);
    UseTerrainAcoustics(*manager, root_path);
    return manager;
#endif
}

} // namespace Luminumbra::Client
