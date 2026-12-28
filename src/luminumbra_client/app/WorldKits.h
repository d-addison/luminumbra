#pragma once

#include "app/InstalledPack.h"
#include "app/WorldContentKit.h"
#include "audio/WorldSounds.h"
#include "luminumbra_common/world/RockField.h"
#include "luminumbra_common/world/SceneSolids.h"
#include "rendering/Canopy.h"
#include "rendering/CanopySurface.h"
#include "rendering/CoverSurface.h"
#include "rendering/FoliageGroundWork.h"
#include "rendering/WorldKitDraws.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
class FoliagePass;
}

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client::App {

struct CaveSet;

// The name in WorldKitContent::props of a piece of a broken prop, counted from 1 like
// World::PropPieceOf. It is a valid instance name and no kit part can have it. The model is centred
// on the collider of the piece.
[[nodiscard]] std::string PropPieceModel(const std::string& part, std::uint64_t piece);

// Everything the installed kit packs contribute to a world, checked and in memory.
struct WorldKitContent {
    using Model = std::shared_ptr<const Rendering::KitModel>;
    struct Trees {
        WorldContentKit kit;
        std::string anchor;
        std::vector<Rendering::Canopy> variants; // One, or three to five.
        // One for each mesh role, or empty for the engine's bark and leaves.
        std::vector<Rendering::CanopyPage> pages;
    };

    std::optional<WorldContentKit> cover;
    // Surface pages for the cover cards, or empty: cards keep the procedural blade.
    std::optional<Rendering::CoverSurface> coverSurface;
    std::map<std::string, Model> plants;        // Part id to its model. Cards cover the rest.
    std::map<std::string, Model> glowingPlants; // Same geometry, rare luminous sites only.
    std::optional<Trees> trees;
    std::vector<Model> rocks;
    World::RockShapes rockShapes;  // Collision of `rocks`, in the same order.
    World::RockShapes trunkShapes; // Collision of `trees`, in the same order.
    // Structure type and piece name, such as {"ruin", "ruin_wall"}, to its model.
    struct Structure {
        Model model;
        std::string material;
    };
    std::map<std::pair<std::string, std::string>, Structure> structures;
    std::shared_ptr<const CaveSet> caves; // Null: the engine's own cave parts.
    // Part id of a loose prop to its model. PropPieceModel names the models of its pieces.
    std::map<std::string, Model> props;
    std::vector<std::string> notices; // Accepted content the engine cannot fully show.
};

// Reads kit.json (luminumbra.world_kit.v1) and the bundles it names from every pack.
// Throws std::runtime_error naming the pack when anything is damaged or does not match.
// `data` is data/common. An empty list gives empty content.
[[nodiscard]] WorldKitContent LoadWorldKits(std::span<const InstalledPack> packs,
                                            const std::filesystem::path& data);

// Kit placement for one client. Render state only: no entity, save or simulation access.
class WorldKits {
public:
    // Loads the packs `installed` finds, once at startup. Returns the refusal, or an empty string.
    std::string Load(const std::filesystem::path& root, InstalledPackSource installed);
    void Adopt(WorldKitContent next);
    WorldKitContent& Content() {
        return content;
    }
    const WorldContentKit* Cover() const {
        return content.cover ? &*content.cover : nullptr;
    }

    bool HasDraws() const {
        return !content.plants.empty() || !content.rocks.empty() || !content.structures.empty();
    }

    // Forget the placements of the previous world.
    void ResetWorld();

    // The seam to whatever scatters rocks. `surface` is the terrain point below the rock.
    // Returns false when this rock stays procedural; the caller then adds its own mesh.
    // Asking again for a placed rock returns true and adds nothing.
    // World::WorldRockFields(CollisionShapes()) blocks where this draws. Both take their
    // points from World::RockSites.
    bool PlaceRock(const glm::vec3& surface);
    // Null when no pack supplies rocks.
    [[nodiscard]] const World::RockShapes& CollisionShapes() const {
        return content.rockShapes;
    }
    // What World::WorldSceneSolids needs from the installed kits.
    [[nodiscard]] World::SolidShapes SceneShapes() const {
        return {content.rockShapes, content.trunkShapes};
    }
    // For a scatter that unloads cells. Takes the same point; unknown points are ignored.
    void RemoveRock(const glm::vec3& surface);

    // True when this column falls inside the active kit plant draw reach.
    [[nodiscard]] bool NeedsPlants(const Rendering::FoliagePass& pass,
                                   const Rendering::FoliageScatterInput& column,
                                   const glm::vec3& eye) const;

    // Near-camera meshes for a share of the ground cover the pass already placed.
    void UpdatePlants(Rendering::FoliagePass& pass,
                      std::span<const Rendering::FoliageScatterInput> columns,
                      const glm::vec3& eye);

    // Draws kit models over the stamped stone of the cairns and ruins around the eye. The
    // stone keeps its collision and stays minable: a piece shows its stone once dug into.
    void UpdateStructures(const Systems::SHIELD_WorldSystem& world, const glm::vec3& eye);

    [[nodiscard]] std::span<const Audio::StructureSurface> Surfaces() const {
        return surfaces;
    }

    // Null when nothing is in reach.
    std::shared_ptr<const Rendering::StaticDrawSnapshot> Draws(const Rendering::LodView& view,
                                                               const glm::vec3& eye);
    const Rendering::KitDrawStats& Stats() const {
        return draws.Stats();
    }

private:
    struct PlantColumn {
        Rendering::FoliageGroundVersion version;
        std::vector<Rendering::KitSite> sites;
    };

    WorldKitContent content;
    Rendering::WorldKitDraws draws;
    std::map<std::uint64_t, Rendering::KitSite> rocks;
    std::map<std::pair<int, int>, PlantColumn> plants;
    bool rocksChanged = false;
    std::optional<glm::vec3> structureEye; // Eye of the last structure query.
    std::vector<Audio::StructureSurface> surfaces;
    std::uint64_t structureEdits = 0;
    int structureAge = 0;
};

// One in kPlantStride placement candidates near the camera becomes a mesh.
inline constexpr std::uint32_t kPlantStride = 640;

[[nodiscard]] std::vector<Rendering::KitSite>
KitPlantSites(const Rendering::FoliagePlacement& placement,
              std::span<const glm::vec4> samples,
              const std::map<std::string, WorldKitContent::Model>& models,
              const std::map<std::string, WorldKitContent::Model>& glowing = {});

} // namespace Luminumbra::Client::App
