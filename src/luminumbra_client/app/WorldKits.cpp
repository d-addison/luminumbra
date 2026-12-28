#include "app/WorldKits.h"

#include "app/CaveContent.h"

#include "app/KitBrowser.h"
#include "core/Log.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/destruction/FractureSet.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include "rendering/AtlasEmission.h"
#include "rendering/ModelDetail.h"
#include "rendering/passes/FoliagePass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <numbers>
#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;
namespace fs = std::filesystem;

constexpr Rendering::KitReach kRockReach{220, 256};
constexpr Rendering::KitReach kPlantReach{40, 256};
constexpr Rendering::KitReach kStructureReach{220, 256};
constexpr float kStructureStep = 32;   // Metres the eye moves before the next query.
constexpr int kStructureRefresh = 120; // Frames, for chunks that load with saved edits.

std::string Read(const fs::path& path) {
    constexpr std::uintmax_t kMaxBytes = 1u << 20;
    if (!fs::is_regular_file(path) || fs::file_size(path) > kMaxBytes)
        throw std::runtime_error("missing or oversized " + path.filename().string());
    Filesystem::ContentInput stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}

fs::path Below(const fs::path& directory, const std::string& relative) {
    const fs::path path(relative);
    Require(!relative.empty() && !path.is_absolute() && path.generic_string() == relative &&
                relative.find_first_of("\\:") == std::string::npos &&
                std::none_of(
                    path.begin(),
                    path.end(),
                    [](const auto& part) { return part.empty() || part == "." || part == ".."; }),
            "invalid directory " + relative);
    return directory / path;
}

const BrowserKit& Bundle(const KitBrowser& browser, const Json& role) {
    const auto key = role.at("bundle").get<std::string>();
    const auto refused = browser.Residency().diagnostics.find(key);
    if (refused != browser.Residency().diagnostics.end())
        throw std::runtime_error(refused->second);
    const auto found = browser.Kits().find(key);
    Require(found != browser.Kits().end(), "bundle " + key + " is not in this pack");
    Require(found->second.manifest.bundle.count == 1, "bundle " + key + " is part of a split kit");
    return found->second;
}

std::string UnsupportedLod(const BrowserKit& kit, const KitPart& part) {
    for (const auto& name : part.lodGlbs) {
        if (const auto& reason = kit.lods.at(name).unsupported; !reason.empty())
            return name + ": " + reason;
    }
    return {};
}

// Replaces the one glowing material of every level with the profile's light and glow.
void AddGlow(const WorldContentKit& kit,
             const Json& profile,
             std::vector<std::shared_ptr<const Rendering::StaticDrawSnapshot>>& levels) {
    constexpr auto kEmissive = static_cast<std::size_t>(Rendering::StaticTextureRole::Emissive);
    const auto glows = [](const Rendering::StaticDraw& draw) {
        return draw.material && draw.material->textures[kEmissive].texture;
    };
    Require(!profile.contains("hum"), "a glow with a hum is not supported yet");
    Require(!profile.contains("masks"), "the glow masks come from the compiled levels");
    auto admitted = profile;
    auto& masks = admitted["masks"] = Json::array();
    std::vector<std::shared_ptr<const Rendering::StaticMaterial>> sources;
    for (const auto& level : levels) {
        std::shared_ptr<const Rendering::StaticMaterial> source;
        for (const auto& draw : level->draws) {
            if (!glows(draw))
                continue;
            Require(!source || source == draw.material, "a glow needs one glowing material");
            source = draw.material;
        }
        Require(source != nullptr, "every level of a glowing part needs an emissive texture");
        masks.push_back(source->textures[kEmissive].texture->identity);
        sources.push_back(std::move(source));
    }
    const auto emission = Rendering::AdmitEmission(kit, admitted, Json::object(), sources);
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const auto lit = std::make_shared<const Rendering::StaticMaterial>(emission.material(i, 0));
        auto next = std::make_shared<Rendering::StaticDrawSnapshot>(*levels[i]);
        for (auto& draw : next->draws)
            if (glows(draw))
                draw.material = lit;
        levels[i] = std::move(next);
    }
}

WorldKitContent::Model LoadModel(const KitBrowser& browser,
                                 const std::string& key,
                                 const std::string& id,
                                 const Json* glow = nullptr,
                                 bool plant = false) {
    const auto& kit = browser.Kits().at(key).manifest;
    const auto& part = kit.parts.at(id);
    std::vector<std::shared_ptr<const Rendering::StaticDrawSnapshot>> levels;
    std::vector<float> deviation;
    for (std::size_t level = 0; level < part.lodGlbs.size(); ++level) {
        auto draws = browser.LoadLod(key, id, level);
        levels.push_back(plant ? Rendering::WithPlantWind(std::move(draws)) : std::move(draws));
        const auto error =
            level < part.maxDeviationM.size() ? part.maxDeviationM[level] : std::nullopt;
        deviation.push_back(static_cast<float>(error.value_or(0)));
    }
    if (glow)
        AddGlow(kit, *glow, levels);
    return Rendering::KitModel::Make(id,
                                     std::move(levels),
                                     std::move(deviation),
                                     part.hero,
                                     part.prop ? part.prop->variation
                                               : Rendering::PropVariationRanges{});
}

// A chain that cannot reach the average budget at any distance is never placed.
std::string OverBudget(const Rendering::KitModel& model) {
    const auto triangles = model.levels.back().triangles;
    if (triangles <= Rendering::kMaxTrianglesPerVisibleInstance)
        return {};
    return "the last LOD of " + model.part + " has " + std::to_string(triangles) +
           " triangles; at most " + std::to_string(Rendering::kMaxTrianglesPerVisibleInstance) +
           " are allowed";
}

std::map<std::string, const Json*> GlowProfiles(const Json& role, const auto& parts) {
    std::map<std::string, const Json*> glows;
    if (role.contains("glow")) {
        Require(role.at("glow").is_array(), "invalid glow list");
        for (const auto& profile : role.at("glow")) {
            const auto id = profile.at("part").get<std::string>();
            Require(std::ranges::find(parts, id) != parts.end() &&
                        glows.emplace(id, &profile).second,
                    "invalid glow part " + id);
        }
    }
    return glows;
}

// Keep the same geometry, wind, LOD errors and textures. Only the masked
// material changes, once per level at load time, never per visible plant.
WorldKitContent::Model DormantPlant(const Rendering::KitModel& plant) {
    auto result = std::make_shared<Rendering::KitModel>(plant);
    for (auto& level : result->levels) {
        auto snapshot = std::make_shared<Rendering::StaticDrawSnapshot>(*level.draws);
        std::shared_ptr<Rendering::StaticMaterial> dormant;
        for (auto& draw : snapshot->draws) {
            if (!draw.material->living_glow)
                continue;
            if (!dormant) {
                dormant = std::make_shared<Rendering::StaticMaterial>(*draw.material);
                dormant->emissive = {};
                dormant->landmark_radius = 0;
                dormant->living_glow = false;
            }
            draw.material = dormant;
        }
        level.draws = std::move(snapshot);
    }
    return result;
}

void LoadCover(const KitBrowser& browser,
               const Json& role,
               const fs::path& data,
               const fs::path& pack,
               WorldKitContent& result) {
    Authoring::KitJson::FieldsOptional(role, {"bundle"}, {"surface", "glow"});
    Require(!result.cover, "another installed kit already supplies the ground cover");
    const auto& kit = Bundle(browser, role);
    const auto bindings = LoadBiomeScatterBindings(Read(data / "atlas_content.json"));
    Require(bindings.kitId == kit.manifest.kitId,
            "the ground cover kit is " + kit.manifest.kitId + ", but the biomes use " +
                bindings.kitId);
    std::set<std::string> parts;
    for (const auto& [scatter, anchor] : bindings.parts) {
        const auto part = kit.manifest.parts.find(anchor);
        if (part == kit.manifest.parts.end()) {
            result.notices.push_back("no part " + anchor + " for " + scatter +
                                     "; its generated plants stay");
            continue;
        }
        Require(part->second.kind == "scatter", "part " + anchor + " is not a scatter part");
        parts.insert(anchor);
        const auto group = kit.manifest.speciesVariants.find(anchor);
        if (group != kit.manifest.speciesVariants.end())
            parts.insert(group->second.begin(), group->second.end());
    }
    Require(!parts.empty(), "the ground cover kit has no part that a biome uses");
    const auto key = role.at("bundle").get<std::string>();
    const auto glows = GlowProfiles(role, parts);
    for (const auto& id : parts) {
        const auto glow = glows.find(id);
        auto reason = UnsupportedLod(kit, kit.manifest.parts.at(id));
        if (reason.empty()) {
            auto model =
                LoadModel(browser, key, id, glow == glows.end() ? nullptr : glow->second, true);
            reason = OverBudget(*model);
            if (reason.empty()) {
                if (glow != glows.end()) {
                    result.glowingPlants.emplace(id, model);
                    model = DormantPlant(*model);
                }
                result.plants.emplace(id, std::move(model));
                continue;
            }
        }
        Require(glow == glows.end(), "glowing plant " + id + " cannot be shown: " + reason);
        result.notices.push_back("part " + id + " shows only as ground cover cards: " + reason);
    }
    result.cover = kit.manifest;
    if (!role.contains("surface"))
        return; // Cards keep the procedural blade, as before.
    const auto& surface = role.at("surface");
    Authoring::KitJson::Fields(surface, {"directory", "sha256"});
    std::set<std::string> scatter;
    for (const auto& [id, part] : kit.manifest.parts)
        if (part.kind == "scatter")
            scatter.insert(id);
    const auto directory = Below(pack, surface.at("directory").get<std::string>());
    auto pages = Rendering::LoadCoverSurface(Read(directory / "surface.json"),
                                             surface.at("sha256").get<std::string>(),
                                             scatter,
                                             directory);
    for (const auto& page : pages.pages)
        result.cover->coverSlots.emplace(page.part, pages.slot(page.part));
    result.coverSurface = std::move(pages);
}

void LoadTrees(const KitBrowser& browser,
               const Json& role,
               const fs::path& pack,
               WorldKitContent& result) {
    Authoring::KitJson::FieldsOptional(role, {"bundle", "anchor", "trees"}, {"surface"});
    Require(!result.trees, "another installed kit already supplies the trees");
    WorldKitContent::Trees trees{
        Bundle(browser, role).manifest, role.at("anchor").get<std::string>(), {}, {}};
    const auto& list = role.at("trees");
    Require(list.is_array() && !list.empty() && list.size() <= 5 && list.size() != 2,
            "a kit needs one tree, or three to five variants");
    for (const auto& tree : list) {
        Authoring::KitJson::Fields(tree, {"directory", "sha256"});
        const auto directory = Below(pack, tree.at("directory").get<std::string>());
        trees.variants.push_back(Rendering::Canopy::Compile(Read(directory / "canopy.json"),
                                                            tree.at("sha256").get<std::string>(),
                                                            trees.kit,
                                                            {},
                                                            directory));
    }
    // A single tree needs no group. A group must be delivered complete.
    auto& groups = trees.kit.speciesVariants;
    const auto group =
        groups.try_emplace(trees.anchor, std::vector<std::string>{trees.anchor}).first;
    std::set<std::string> expected(group->second.begin(), group->second.end());
    for (const auto& tree : trees.variants)
        Require(expected.erase(tree.part) == 1, "tree " + tree.part + " is not in " + trees.anchor);
    Require(expected.empty(), "missing tree variant for " + trees.anchor);
    if (role.contains("surface")) {
        const auto& surface = role.at("surface");
        Authoring::KitJson::Fields(surface, {"directory", "sha256"});
        const auto directory = Below(pack, surface.at("directory").get<std::string>());
        trees.pages = Rendering::LoadCanopySurface(Read(directory / "surface.json"),
                                                   surface.at("sha256").get<std::string>(),
                                                   trees.variants,
                                                   directory);
    }
    result.trees = std::move(trees);
}

WorldKitContent::Model PropModel(const KitBrowser& browser,
                                 const BrowserKit& kit,
                                 const std::string& key,
                                 const std::string& role,
                                 const std::string& id,
                                 const Json* glow) {
    const auto part = kit.manifest.parts.find(id);
    Require(part != kit.manifest.parts.end() && part->second.kind == "prop",
            role + " " + id + " is not a prop part");
    const auto unsupported = UnsupportedLod(kit, part->second);
    Require(unsupported.empty(), role + " " + id + " cannot be shown: " + unsupported);
    auto model = LoadModel(browser, key, id, glow);
    const auto over = OverBudget(*model);
    Require(over.empty(), over);
    return model;
}

void LoadRocks(const KitBrowser& browser, const Json& role, WorldKitContent& result) {
    Authoring::KitJson::FieldsOptional(role, {"bundle", "parts"}, {"glow"});
    const auto& kit = Bundle(browser, role);
    const auto key = role.at("bundle").get<std::string>();
    const auto parts = role.at("parts").get<std::vector<std::string>>();
    Require(!parts.empty() && parts.size() <= 64 &&
                std::set<std::string>(parts.begin(), parts.end()).size() == parts.size(),
            "invalid rock list");
    const auto glows = GlowProfiles(role, parts);
    for (const auto& id : parts) {
        const auto glow = glows.find(id);
        result.rocks.push_back(
            PropModel(browser, kit, key, "rock", id, glow == glows.end() ? nullptr : glow->second));
    }
}

// The stone below stays solid and visible, so a model that does not reach around it would
// show both. A voxel fills half a metre around its lattice point. The underside is buried.
bool Encloses(const Rendering::KitModel& model, const World::StructurePiece& piece) {
    constexpr double kTolerance = 0.001;
    glm::dvec3 low(std::numeric_limits<double>::max());
    glm::dvec3 high(std::numeric_limits<double>::lowest());
    for (const auto& box : piece.boxes) {
        low = glm::min(low, glm::dvec3(box.min) - 0.5);
        high = glm::max(high, glm::dvec3(box.min + box.size) - 0.5);
    }
    for (const auto& level : model.levels) {
        glm::dvec3 from(std::numeric_limits<double>::max());
        glm::dvec3 to(std::numeric_limits<double>::lowest());
        for (const auto& draw : level.draws->draws)
            for (int axis = 0; axis < 3; ++axis) {
                const auto i = static_cast<std::size_t>(axis);
                from[axis] = std::min<double>(from[axis], draw.world_bounds.minimum[i]);
                to[axis] = std::max<double>(to[axis], draw.world_bounds.maximum[i]);
            }
        if (from.x > low.x + kTolerance || from.z > low.z + kTolerance ||
            to.x < high.x - kTolerance || to.y < high.y - kTolerance || to.z < high.z - kTolerance)
            return false;
    }
    return true;
}

void LoadStructures(const KitBrowser& browser,
                    const Json& role,
                    const fs::path& data,
                    WorldKitContent& result) {
    Authoring::KitJson::Fields(role, {"bundle", "pieces"});
    const auto& kit = Bundle(browser, role);
    const auto key = role.at("bundle").get<std::string>();
    const auto& types = role.at("pieces");
    Require(types.is_object() && !types.empty(), "invalid structure list");
    for (const auto& [type, names] : types.items()) {
        const bool plain = !type.empty() && type.find_first_of("/\\:.") == std::string::npos;
        Require(plain && fs::is_directory(data / "structures" / type), "unknown structure " + type);
        const auto pool = World::LoadStructureTemplatePool(data / "structures" / type, type);
        Require(pool.ok(), "structure " + type + " has invalid templates");
        Require(names.is_object() && !names.empty(), "structure " + type + " names no piece");
        for (const auto& [name, value] : names.items()) {
            const auto piece = std::ranges::find(pool.pieces, name, &World::StructurePiece::name);
            Require(piece != pool.pieces.end(), "structure " + type + " has no piece " + name);
            const auto id = value.get<std::string>();
            auto model = PropModel(browser, kit, key, "structure part", id, nullptr);
            Require(Encloses(*model, *piece),
                    "structure part " + id + " does not cover the stone of " + name);
            const auto& prop = kit.manifest.parts.at(id).prop;
            if (!prop || prop->materialId.empty())
                throw std::invalid_argument("missing structure material " + id);
            WorldKitContent::Structure structure{std::move(model), prop->materialId};
            Require(result.structures.emplace(std::pair(type, name), std::move(structure)).second,
                    "another installed kit already supplies " + type + " " + name);
        }
    }
}

void LoadCaves(const KitBrowser& browser, const Json& role, WorldKitContent& result) {
    Authoring::KitJson::Fields(role, {"bundle", "parts"});
    Require(!result.caves, "another installed kit already supplies the cave parts");
    const auto& kit = Bundle(browser, role);
    const auto key = role.at("bundle").get<std::string>();
    auto caves = std::make_shared<CaveSet>();
    caves->kit = kit.manifest;
    const auto& list = role.at("parts");
    Require(list.is_array() && !list.empty() && list.size() <= 64, "invalid cave part list");
    std::set<std::string> seen;
    for (const auto& entry : list) {
        Authoring::KitJson::FieldsOptional(entry, {"part", "role", "attachment"}, {"glow"});
        CaveSet::Part cave;
        cave.part = entry.at("part").get<std::string>();
        cave.attachment = entry.at("attachment").get<std::string>();
        const auto name = entry.at("role").get<std::string>();
        Require(name == "floor" || name == "ceiling" || name == "wall", "cave role " + name);
        cave.role = name == "ceiling" ? World::CaveRole::Ceiling
                    : name == "wall"  ? World::CaveRole::Wall
                                      : World::CaveRole::Floor;
        const auto part = kit.manifest.parts.find(cave.part);
        const auto unlisted = "cave part " + cave.part + " is not a listed-once prop part";
        Require(part != kit.manifest.parts.end(), unlisted);
        const auto& propOf = part->second.prop;
        const auto* prop = propOf ? &*propOf : nullptr;
        Require(prop && !part->second.lodGlbs.empty() && seen.insert(cave.part).second, unlisted);
        Require(std::ranges::find(prop->sockets, cave.attachment, &KitSocket::name) !=
                    prop->sockets.end(),
                "cave part " + cave.part + " has no socket " + cave.attachment);
        const auto unsupported = UnsupportedLod(kit, part->second);
        Require(unsupported.empty(), "cave part " + cave.part + " cannot be shown: " + unsupported);
        const auto model = LoadModel(browser, key, cave.part);
        const auto over = OverBudget(*model);
        Require(over.empty(), over);
        std::vector<std::shared_ptr<const Rendering::StaticMaterial>> materials;
        for (std::size_t level = 0; level < model->levels.size(); ++level) {
            const auto& snapshot = model->levels[level].draws;
            Require(!snapshot->draws.empty(), "cave part " + cave.part + " has an empty level");
            materials.push_back(snapshot->draws.front().material);
            for (const auto& draw : snapshot->draws) {
                if (entry.contains("glow"))
                    Require(draw.material == materials.back(),
                            "cave part " + cave.part + " needs one glowing material per level");
                else
                    Require(draw.material->landmark_radius == 0 &&
                                draw.material->emissive == std::array<double, 3>{},
                            "cave part " + cave.part + " emits light without a glow profile");
            }
            caves->assets.models.emplace(part->second.lodGlbs[level], snapshot);
        }
        if (entry.contains("glow")) {
            auto profile = entry.at("glow");
            Require(profile.at("part") == cave.part && !profile.contains("hum") &&
                        !profile.contains("masks"),
                    "invalid glow for " + cave.part);
            constexpr auto kEmissive =
                static_cast<std::size_t>(Rendering::StaticTextureRole::Emissive);
            auto& masks = profile["masks"] = Json::array();
            for (const auto& material : materials) {
                Require(material->textures[kEmissive].texture != nullptr,
                        "every level of a glowing part needs an emissive texture");
                masks.push_back(material->textures[kEmissive].texture->identity);
            }
            static_cast<void>(
                Rendering::AdmitEmission(kit.manifest, profile, Json::object(), materials));
            cave.light = std::make_shared<const Json>(std::move(profile));
        }
        caves->parts.push_back(std::move(cave));
    }
    result.caves = std::move(caves);
}

// The models of the pieces that the kit has compiled meshes for. World::LoadPropKinds counts the
// same fragments in the same order. PropDraws makes a box for a piece without a model.
void LoadPieces(const KitBrowser& browser,
                const std::string& key,
                const std::string& id,
                const Destruction::FractureSet& fractures,
                std::map<std::string, WorldKitContent::Model>& models) {
    std::uint64_t piece = 0;
    for (const auto& fragment : fractures.fragments) {
        if (fragment.stage != Destruction::FragmentStageClass::Break)
            continue;
        const auto name = PropPieceModel(id, ++piece);
        const auto draws = browser.LoadFragment(key, id, fragment.id);
        if (!draws)
            continue;
        auto center = Rendering::kStaticIdentity;
        for (std::size_t axis = 0; axis < 3; ++axis)
            center[12 + axis] = -fragment.collider_center_mm[axis] / 1000.0;
        auto model =
            Rendering::KitModel::Make(name,
                                      {Rendering::PlaceStaticDraws(*draws, name, center, 0)},
                                      {0.0f},
                                      false,
                                      Rendering::PropVariationRanges{});
        const auto over = OverBudget(*model);
        Require(over.empty(), over);
        models.emplace(name, std::move(model));
    }
}

// Their collision, masses and pieces are read by World::LoadPropKinds.
void LoadProps(const KitBrowser& browser, const Json& role, WorldKitContent& result) {
    Authoring::KitJson::Fields(role, {"bundle", "parts"});
    const auto& kit = Bundle(browser, role);
    const auto key = role.at("bundle").get<std::string>();
    const auto parts = role.at("parts").get<std::vector<std::string>>();
    Require(!parts.empty() && parts.size() <= 64, "invalid loose prop list");
    for (const auto& id : parts) {
        Require(result.props.emplace(id, PropModel(browser, kit, key, "loose prop", id, nullptr))
                    .second,
                "loose prop " + id + " is named twice");
        const auto& prop = kit.manifest.parts.at(id).prop;
        if (prop && prop->fractureSet)
            LoadPieces(browser, key, id, *prop->fractureSet, result.props);
    }
}

double Unit(std::uint64_t hash) {
    return static_cast<double>(hash >> 40) / 16777216.0;
}
} // namespace

std::string PropPieceModel(const std::string& part, std::uint64_t piece) {
    return part + ":" + std::to_string(piece);
}

WorldKitContent LoadWorldKits(std::span<const InstalledPack> packs, const fs::path& data) {
    WorldKitContent result;
    KitTotals total;
    for (const auto& pack : packs) {
        try {
            const auto document = Authoring::KitJson::Parse(Read(pack.directory / "kit.json"));
            Authoring::KitJson::FieldsOptional(
                document, {"schema"}, {"cover", "canopy", "rocks", "structures", "caves", "props"});
            Require(document.at("schema") == "luminumbra.world_kit.v1", "unknown kit.json schema");
            Require(document.size() > 1, "kit.json names no content");
            KitBrowser browser;
            browser.Load(pack.directory / "library",
                         pack.directory / "installed",
                         pack.directory / "cache",
                         data);
            total.kits += browser.Residency().loaded.kits;
            total.bytes += browser.Residency().loaded.bytes;
            Require(total.kits <= KitResidency::maxKits && total.bytes <= KitResidency::maxBytes,
                    "the installed kits exceed the kit memory limit");
            if (document.contains("cover"))
                LoadCover(browser, document.at("cover"), data, pack.directory, result);
            if (document.contains("canopy"))
                LoadTrees(browser, document.at("canopy"), pack.directory, result);
            if (document.contains("rocks"))
                LoadRocks(browser, document.at("rocks"), result);
            if (document.contains("structures"))
                LoadStructures(browser, document.at("structures"), data, result);
            if (document.contains("caves"))
                LoadCaves(browser, document.at("caves"), result);
            if (document.contains("props"))
                LoadProps(browser, document.at("props"), result);
        } catch (const std::exception& error) {
            throw std::runtime_error("Kit pack " + pack.id + " was refused: " + error.what());
        }
    }
    std::vector<fs::path> directories;
    for (const auto& pack : packs)
        directories.push_back(pack.directory);
    if (result.trees)
        result.trunkShapes = World::LoadTrunkShapes(directories);
    if (!result.rocks.empty()) {
        result.rockShapes = World::LoadRockShapes(directories);
        Require(result.rockShapes && result.rockShapes->size() == result.rocks.size(),
                "the rock collision data does not match the rock models");
    }
    return result;
}

std::string WorldKits::Load(const fs::path& root, InstalledPackSource installed) {
    try {
        const auto packs = installed(root);
        Adopt(LoadWorldKits(packs, root / "data/common"));
        for (const auto& notice : content.notices)
            LUMINUMBRA_CORE_WARN("World kit: {}", notice);
        LUMINUMBRA_CORE_INFO(
            "World kits: {} packs, {} plant models, {} trees, {} rocks, {} structure pieces",
            packs.size(),
            content.plants.size(),
            content.trees ? content.trees->variants.size() : 0,
            content.rocks.size(),
            content.structures.size());
        return {};
    } catch (const std::exception& error) {
        Adopt({});
        return error.what();
    }
}

void WorldKits::Adopt(WorldKitContent next) {
    ResetWorld();
    content = std::move(next);
}

void WorldKits::ResetWorld() {
    draws.Clear();
    rocks.clear();
    plants.clear();
    rocksChanged = false;
    structureEye.reset();
    surfaces.clear();
}

bool WorldKits::PlaceRock(const glm::vec3& surface) {
    if (!content.rockShapes)
        return false;
    const auto choice = World::ChooseRock(surface, *content.rockShapes);
    if (!choice)
        return false;
    if (rocks.contains(choice->id))
        return true; // A cell that streams in again asks for the same rock.
    Rendering::KitSite site;
    site.id = choice->id;
    site.model = content.rocks[choice->shape];
    site.ground = surface;
    site.yaw = choice->yaw;
    site.scale = choice->scale;
    // The site rests on the model's lowest point; the choice places the part origin.
    site.sink = choice->sink - site.model->bottom * choice->scale;
    rocks.emplace(choice->id, std::move(site));
    rocksChanged = true;
    return true;
}

void WorldKits::RemoveRock(const glm::vec3& surface) {
    if (rocks.erase(World::RockId(surface)) != 0)
        rocksChanged = true;
}

std::vector<Rendering::KitSite>
KitPlantSites(const Rendering::FoliagePlacement& placement,
              std::span<const glm::vec4> samples,
              const std::map<std::string, WorldKitContent::Model>& models,
              const std::map<std::string, WorldKitContent::Model>& glowing) {
    std::vector<Rendering::KitSite> sites;
    // A phase per column keeps the kept candidates from lining up between columns.
    auto index = static_cast<std::uint32_t>(placement.basis % kPlantStride);
    for (; index < samples.size() && index < placement.count; index += kPlantStride) {
        const auto& sample = samples[index];
        if (!(sample.w > 0))
            continue;
        const auto& card =
            placement.cover->cards.at(Rendering::FoliagePlacement::card_index(sample.w));
        const auto model = models.find(card.part);
        if (model == models.end())
            continue;
        const auto hash = Rendering::foliage_candidate_hash(placement.basis, index);
        Rendering::KitSite site;
        site.id = hash;
        site.model = model->second;
        // One in eight already accepted mesh sites of an opted-in variant.
        // Use the stable placement id, independent of camera, LOD and time.
        if (hash % 8 == 0) {
            if (const auto lit = glowing.find(card.part); lit != glowing.end())
                site.model = lit->second;
        }
        site.ground = {sample.x, sample.y, sample.z};
        site.yaw = 2 * std::numbers::pi * Unit(Rendering::foliage_splitmix64(hash));
        site.scale = Rendering::foliage_size_jitter(hash);
        sites.push_back(std::move(site));
    }
    return sites;
}

bool WorldKits::NeedsPlants(const Rendering::FoliagePass& pass,
                            const Rendering::FoliageScatterInput& column,
                            const glm::vec3& eye) const {
    if (content.plants.empty())
        return false;
    const auto* cover = pass.enabled() ? pass.cover() : nullptr;
    if (!cover || !cover->keyed)
        return false;
    const auto half = .5f * column.extent_m;
    const glm::vec2 offset{column.origin.x + half - eye.x, column.origin.z + half - eye.z};
    return glm::length(offset) <= static_cast<float>(kPlantReach.distance) + 1.5f * half;
}

void WorldKits::UpdatePlants(Rendering::FoliagePass& pass,
                             std::span<const Rendering::FoliageScatterInput> columns,
                             const glm::vec3& eye) {
    if (content.plants.empty())
        return;
    const auto* cover = pass.enabled() ? pass.cover() : nullptr;
    std::map<std::pair<int, int>, PlantColumn> next;
    bool changed = false;
    if (cover && cover->keyed) {
        for (const auto& column : columns) {
            if (!NeedsPlants(pass, column, eye))
                continue;
            const std::pair key{column.chunk_xz.x, column.chunk_xz.y};
            const auto old = plants.find(key);
            Rendering::FoliageGroundVersion version;
            const auto* samples = pass.finished_ground_samples(column, version);
            if (old != plants.end() && (!samples || old->second.version == version)) {
                // An edited column keeps its plants until the new ground is ready.
                next.insert(plants.extract(old));
            } else if (samples) {
                const Rendering::FoliagePlacement placement(column, cover, pass.density_scale());
                auto sites =
                    KitPlantSites(placement, *samples, content.plants, content.glowingPlants);
                next.insert_or_assign(key, PlantColumn{version, std::move(sites)});
                changed = true;
            }
        }
    }
    changed = changed || !plants.empty(); // Columns left behind.
    plants = std::move(next);
    if (!changed)
        return;
    std::vector<Rendering::KitSite> sites;
    for (const auto& [key, column] : plants)
        sites.insert(sites.end(), column.sites.begin(), column.sites.end());
    draws.SetSites(Rendering::KitChannel::Plant, kPlantReach, std::move(sites));
}

void WorldKits::UpdateStructures(const Systems::SHIELD_WorldSystem& world, const glm::vec3& eye) {
    const auto edits = world.collision_edit_revision();
    if (structureEye && glm::distance(*structureEye, eye) < kStructureStep &&
        structureEdits == edits && ++structureAge < kStructureRefresh)
        return;
    structureEye = eye;
    structureEdits = edits;
    structureAge = 0;
    // Without a mesh pack only nearby collision boxes are needed for sound.
    constexpr int audible = 80;
    const auto reach =
        content.structures.empty() ? audible : static_cast<int>(kStructureReach.distance);
    surfaces.clear();
    const int x = static_cast<int>(std::floor(eye.x));
    const int z = static_cast<int>(std::floor(eye.z));
    std::vector<Rendering::KitSite> sites;
    for (const auto& placed :
         world.StructurePieces(x - reach, z - reach, x + reach + 1, z + reach + 1)) {
        const auto model = content.structures.find({placed.pool->type, placed.piece->name});
        if (!placed.intact)
            continue;
        for (const auto& box : placed.piece->boxes) {
            const auto low = glm::vec3(placed.origin + box.min) - 0.5f;
            const auto high = low + glm::vec3(box.size);
            if (glm::distance(eye, glm::clamp(eye, low, high)) > audible)
                continue;
            const auto material =
                model != content.structures.end()
                    ? std::string_view(model->second.material)
                    : Audio::GroundMaterialId(static_cast<MaterialType>(box.material));
            if (!material.empty())
                surfaces.push_back({placed.id, low, high, std::string(material)});
        }
        if (model == content.structures.end())
            continue;
        Rendering::KitSite site;
        site.id = placed.id;
        site.model = model->second.model;
        site.ground = glm::dvec3(placed.origin);
        site.sink = -site.model->bottom; // The part origin is the piece origin.
        sites.push_back(std::move(site));
    }
    draws.SetSites(Rendering::KitChannel::Structure, kStructureReach, std::move(sites));
}

std::shared_ptr<const Rendering::StaticDrawSnapshot>
WorldKits::Draws(const Rendering::LodView& view, const glm::vec3& eye) {
    if (rocksChanged) {
        std::vector<Rendering::KitSite> sites;
        for (const auto& [id, site] : rocks)
            sites.push_back(site);
        draws.SetSites(Rendering::KitChannel::Rock, kRockReach, std::move(sites));
        rocksChanged = false;
    }
    return draws.Select(view, eye);
}

} // namespace Luminumbra::Client::App
