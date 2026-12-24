#include "app/WorldKits.h"

#include "app/CaveContent.h"

#include "app/KitBrowser.h"
#include "core/Log.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "rendering/AtlasEmission.h"
#include "rendering/ModelDetail.h"
#include "rendering/passes/FoliagePass.h"

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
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
constexpr std::uint64_t kRockShare = 4; // One rock in four comes from the kit.
constexpr double kRockSink = 0.08;      // Share of the height below the surface.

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
                                 const Json* glow = nullptr) {
    const auto& kit = browser.Kits().at(key).manifest;
    const auto& part = kit.parts.at(id);
    std::vector<std::shared_ptr<const Rendering::StaticDrawSnapshot>> levels;
    std::vector<float> deviation;
    for (std::size_t level = 0; level < part.lodGlbs.size(); ++level) {
        levels.push_back(browser.LoadLod(key, id, level));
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

void LoadCover(const KitBrowser& browser,
               const Json& role,
               const fs::path& data,
               WorldKitContent& result) {
    Authoring::KitJson::Fields(role, {"bundle"});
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
    for (const auto& id : parts) {
        auto reason = UnsupportedLod(kit, kit.manifest.parts.at(id));
        if (reason.empty()) {
            auto model = LoadModel(browser, key, id);
            reason = OverBudget(*model);
            if (reason.empty()) {
                result.plants.emplace(id, std::move(model));
                continue;
            }
        }
        result.notices.push_back("part " + id + " shows only as ground cover cards: " + reason);
    }
    result.cover = kit.manifest;
}

void LoadTrees(const KitBrowser& browser,
               const Json& role,
               const fs::path& pack,
               WorldKitContent& result) {
    Authoring::KitJson::Fields(role, {"bundle", "anchor", "trees"});
    Require(!result.trees, "another installed kit already supplies the trees");
    WorldKitContent::Trees trees{
        Bundle(browser, role).manifest, role.at("anchor").get<std::string>(), {}};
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
    result.trees = std::move(trees);
}

void LoadRocks(const KitBrowser& browser, const Json& role, WorldKitContent& result) {
    Authoring::KitJson::FieldsOptional(role, {"bundle", "parts"}, {"glow"});
    const auto& kit = Bundle(browser, role);
    const auto key = role.at("bundle").get<std::string>();
    const auto parts = role.at("parts").get<std::vector<std::string>>();
    Require(!parts.empty() && parts.size() <= 64 &&
                std::set<std::string>(parts.begin(), parts.end()).size() == parts.size(),
            "invalid rock list");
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
    for (const auto& id : parts) {
        const auto part = kit.manifest.parts.find(id);
        Require(part != kit.manifest.parts.end() && part->second.kind == "prop",
                "rock " + id + " is not a prop part");
        const auto unsupported = UnsupportedLod(kit, part->second);
        Require(unsupported.empty(), "rock " + id + " cannot be shown: " + unsupported);
        const auto glow = glows.find(id);
        auto model = LoadModel(browser, key, id, glow == glows.end() ? nullptr : glow->second);
        const auto over = OverBudget(*model);
        Require(over.empty(), over);
        result.rocks.push_back(std::move(model));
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
        Require(part != kit.manifest.parts.end() && part->second.prop &&
                    !part->second.lodGlbs.empty() && seen.insert(cave.part).second,
                "cave part " + cave.part + " is not a listed-once prop part");
        Require(std::ranges::find(part->second.prop->sockets, cave.attachment, &KitSocket::name) !=
                    part->second.prop->sockets.end(),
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

// Placement already depends on the world seed, so its position is seed enough. The kit
// draws from its own stream and never advances the scatter's.
std::uint64_t RockId(const glm::vec3& surface) {
    return Rendering::foliage_splitmix64(
        (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(surface.x)) << 32) |
        std::bit_cast<std::uint32_t>(surface.z));
}

double Unit(std::uint64_t hash) {
    return static_cast<double>(hash >> 40) / 16777216.0;
}
} // namespace

WorldKitContent LoadWorldKits(std::span<const InstalledPack> packs, const fs::path& data) {
    WorldKitContent result;
    KitTotals total;
    for (const auto& pack : packs) {
        try {
            const auto document = Authoring::KitJson::Parse(Read(pack.directory / "kit.json"));
            // Roles for ruins and cairns join this list with their placement rules.
            Authoring::KitJson::FieldsOptional(
                document, {"schema"}, {"cover", "canopy", "rocks", "caves"});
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
                LoadCover(browser, document.at("cover"), data, result);
            if (document.contains("canopy"))
                LoadTrees(browser, document.at("canopy"), pack.directory, result);
            if (document.contains("rocks"))
                LoadRocks(browser, document.at("rocks"), result);
            if (document.contains("caves"))
                LoadCaves(browser, document.at("caves"), result);
        } catch (const std::exception& error) {
            throw std::runtime_error("Kit pack " + pack.id + " was refused: " + error.what());
        }
    }
    return result;
}

std::string WorldKits::Load(const fs::path& root) {
    try {
        const auto packs = InstalledKitPacks(root);
        Adopt(LoadWorldKits(packs, root / "data/common"));
        for (const auto& notice : content.notices)
            LUMINUMBRA_CORE_WARN("World kit: {}", notice);
        LUMINUMBRA_CORE_INFO("World kits: {} packs, {} plant models, {} trees, {} rocks",
                             packs.size(),
                             content.plants.size(),
                             content.trees ? content.trees->variants.size() : 0,
                             content.rocks.size());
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
}

bool WorldKits::PlaceRock(const glm::vec3& surface) {
    if (content.rocks.empty())
        return false;
    auto hash = RockId(surface);
    if (hash % kRockShare != 0)
        return false;
    const auto id = hash;
    if (rocks.contains(id))
        return true; // A cell that streams in again asks for the same rock.
    const auto next = [&hash] {
        return hash = Rendering::foliage_splitmix64(hash);
    };
    Rendering::KitSite site;
    site.id = id;
    site.model = content.rocks[next() % content.rocks.size()];
    site.ground = surface;
    site.yaw = 2 * std::numbers::pi * Unit(next());
    site.scale = 0.85 + 0.35 * Unit(next());
    site.sink = kRockSink * site.model->height * site.scale;
    rocks.emplace(id, std::move(site));
    rocksChanged = true;
    return true;
}

void WorldKits::RemoveRock(const glm::vec3& surface) {
    if (rocks.erase(RockId(surface)) != 0)
        rocksChanged = true;
}

std::vector<Rendering::KitSite>
KitPlantSites(const Rendering::FoliagePlacement& placement,
              std::span<const glm::vec4> samples,
              const std::map<std::string, WorldKitContent::Model>& models) {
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
        site.ground = {sample.x, sample.y, sample.z};
        site.yaw = 2 * std::numbers::pi * Unit(Rendering::foliage_splitmix64(hash));
        site.scale = Rendering::foliage_size_jitter(hash);
        sites.push_back(std::move(site));
    }
    return sites;
}

void WorldKits::UpdatePlants(const Rendering::FoliagePass& pass,
                             std::span<const Rendering::FoliageScatterInput> columns,
                             const glm::vec3& eye) {
    if (content.plants.empty())
        return;
    const auto* cover = pass.enabled() ? pass.cover() : nullptr;
    std::map<std::pair<int, int>, PlantColumn> next;
    bool changed = false;
    if (cover && cover->keyed) {
        for (const auto& column : columns) {
            const auto half = .5f * column.extent_m;
            const glm::vec2 offset{column.origin.x + half - eye.x, column.origin.z + half - eye.z};
            if (glm::length(offset) > static_cast<float>(kPlantReach.distance) + 1.5f * half)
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
                next.insert_or_assign(
                    key, PlantColumn{version, KitPlantSites(placement, *samples, content.plants)});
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
