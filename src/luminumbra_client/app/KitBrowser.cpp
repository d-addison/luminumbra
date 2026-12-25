#include "app/KitBrowser.h"

#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/destruction/FractureSet.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "rendering/static_scene/MaterialLibrary.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace Luminumbra::Client::App {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using Authoring::Detail::Sha256;
constexpr std::size_t bundleLimit = 512u * 1024 * 1024;

std::string Read(const fs::path& file, std::size_t limit = 16u * 1024 * 1024) {
    const auto size = fs::file_size(file);
    if (fs::is_symlink(file) || !fs::is_regular_file(file) || size == 0 || size > limit)
        throw std::invalid_argument("Invalid kit member " + file.filename().string());
    std::string bytes(static_cast<std::size_t>(size), '\0');
    std::ifstream input(file, std::ios::binary);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) || input.peek() != EOF)
        throw std::invalid_argument("Cannot read " + file.filename().string());
    return bytes;
}

// The item origin of a prop, in part space.
glm::dvec3 Pivot(const KitProp& prop) {
    glm::dvec3 pivot = glm::make_vec3(prop.bench.origin.data());
    for (std::size_t i = 0; i < prop.itemOrigin.size(); ++i)
        pivot += prop.itemOrigin[i] * glm::make_vec3(prop.bench.axes[i].data());
    return pivot;
}

std::span<const std::uint8_t> Bytes(const std::string& bytes) {
    return {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
}

WorldContentKit ReadPinnedKit(const fs::path& directory, const Json& pin, const fs::path& data) {
    const auto& members = pin.at("members");
    std::map<std::string, std::string> storage;
    KitGlbs glbs;
    std::size_t remaining = bundleLimit;
    // Enumerate the installed tree, never resolve producer-supplied filenames.
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
        if (entry.is_symlink())
            throw std::invalid_argument("Unexpected kit link");
        if (entry.is_directory())
            continue;
        const auto name = entry.path().lexically_relative(directory).generic_string();
        const auto& identity = members.at(name);
        auto& bytes = storage[name];
        bytes = Read(entry.path(), remaining);
        remaining -= bytes.size();
        if (identity.at("size") != bytes.size() || identity.at("sha256") != Sha256(Bytes(bytes)))
            throw std::invalid_argument("Kit member pin mismatch: " + name);
        if (name != "manifest.json")
            glbs.emplace(name, Bytes(bytes));
    }
    if (storage.size() != members.size())
        throw std::invalid_argument("Incomplete kit installation");
    const auto& manifest = storage.at("manifest.json");
    if (Json::parse(manifest).at("schema") == "luminumbra.asset_kit.v2") {
        const auto materials =
            Materials::PhysicalMaterialRegistry::Parse(Read(data / "physical_materials.json"));
        // The exact manifest bytes were independently pinned above. The v2
        // loader takes the canonical projection of those same approved bytes.
        return LoadAssetKit(manifest, glbs, AssetKitDigest(manifest), {[&](std::string_view id) {
                                return materials.Find(id) != nullptr;
                            }});
    }
    return LoadWorldContentKit(Read(data / "atlas_biomes.json"),
                               Read(data / "atlas_content.json"),
                               manifest,
                               glbs,
                               pin.at("world_content_sha256").get<std::string>());
}

bool Digest(const std::string& text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::uint64_t SumBytes(std::uint64_t a, std::uint64_t b) {
    // Even an unrepresentable request must stay over budget.
    return a + std::min(b, UINT64_MAX - a);
}

fs::path LibraryPack(const fs::path& cache, const std::string& pin) {
    const auto pack = cache / "matlib" / pin;
    if (fs::is_symlink(pack.parent_path()) || fs::is_symlink(pack))
        throw std::invalid_argument("matlib.inventory: unexpected directory link");
    return pack;
}

std::invalid_argument LibraryError(const std::string& context, const std::exception& error) {
    return std::invalid_argument("matlib.placement " + context + ": " + error.what() +
                                 ". Restore the pinned pack and rerun prepare_kit_browser.py "
                                 "with --matlib DIR SHA256.");
}

void MeasureKit(BrowserKit& kit, const fs::path& cache) {
    for (const auto& [name, usage] : kit.manifest.glbUsage) {
        kit.glbBytes = SumBytes(kit.glbBytes, usage.glbBytes);
        kit.textureBytes = SumBytes(kit.textureBytes, usage.textureBytes);
    }
    // A single linked LOD can bring in the entire shared array. Charge it once per kit.
    std::set<std::string> packs;
    for (const auto& [name, slots] : kit.manifest.librarySlots) {
        for (const auto& slot : slots) {
            if (!packs.insert(slot.pin).second)
                continue;
            try {
                if (!Digest(slot.pin))
                    throw std::invalid_argument("matlib.pin: invalid digest");
                const auto pack = LibraryPack(cache, slot.pin);
                const auto bytes = Rendering::MaterialLibrary::TextureBytes(pack, slot.pin);
                kit.textureBytes = SumBytes(kit.textureBytes, bytes);
            } catch (const std::exception& error) {
                throw LibraryError(name + " (" + slot.id + ", " + slot.pin + ")", error);
            }
        }
    }
}

// `entry` is the compiled form of the bytes `source`. `name` is the GLB of the kit it comes from.
BrowserLod Receipt(const Json& entry,
                   const WorldContentKit& kit,
                   const std::string& name,
                   const std::string& source) {
    BrowserLod result;
    result.source = source;
    const auto slots = kit.librarySlots.find(name);
    if (slots != kit.librarySlots.end()) {
        if (!entry.contains("matlib") || !entry.at("matlib").is_string() ||
            !entry.contains("bindings") || !entry.at("bindings").is_string())
            throw std::invalid_argument("matlib.required: missing library receipt for " + name);
        result.libraryPin = entry.at("matlib").get<std::string>();
        result.bindings = entry.at("bindings").get<std::string>();
        if (!Digest(result.libraryPin) || !Digest(result.bindings))
            throw std::invalid_argument("matlib.pin: invalid digest for " + name);
        for (const auto& slot : slots->second) {
            if (slot.pin != result.libraryPin)
                throw std::invalid_argument("matlib.pin: GLB and cache disagree for " + name);
            result.finishes.emplace(slot.id, slot.finish);
        }
        return result;
    }
    if (entry.contains("matlib") || entry.contains("bindings"))
        throw std::invalid_argument("matlib.stale: unexpected library receipt for " + name);
    result.finishes = entry.at("finishes").get<decltype(result.finishes)>();
    result.unsupported = entry.value("unsupported", "");
    if (result.unsupported.empty()) {
        result.generation = entry.at("generation").get<std::string>();
        result.digest = entry.at("sha256").get<std::string>();
    }
    return result;
}

BrowserLod LodReceipt(const Json& index, const WorldContentKit& kit, const std::string& name) {
    const auto& source = kit.glbDigests.at(name);
    if (kit.librarySlots.contains(name) && !index.contains(source))
        throw std::invalid_argument("matlib.required: missing compiled LOD for " + name);
    return Receipt(index.at(source), kit, name, source);
}

using Libraries = std::map<std::string, Rendering::MaterialLibrary>;

void AdmitLibraryLod(BrowserLod& lod,
                     const std::vector<KitLibrarySlot>& slots,
                     const std::optional<KitProp>& prop,
                     const fs::path& cache,
                     const fs::path& registry,
                     Libraries& libraries) {
    if (prop && prop->morph)
        throw std::invalid_argument("matlib.profile: morph parts cannot use shared materials");
    auto [packIt, inserted] = libraries.try_emplace(lod.libraryPin);
    auto& library = packIt->second;
    if (inserted) {
        const auto pack = LibraryPack(cache, lod.libraryPin);
        library = Rendering::MaterialLibrary::Load(pack, lod.libraryPin, registry);
    }

    // Several parts can share a GLB but assign different physical materials to its slots.
    std::set<const Rendering::StaticMaterial*> allowed;
    for (const auto& slot : slots) {
        const auto& surface = library.Resolve(slot.id, slot.strip);
        if (surface.finish != slot.finish)
            throw std::invalid_argument("matlib.finish: " + slot.name + " expects " + slot.finish +
                                        " but " + slot.id + " uses " + surface.finish);
        if (prop) {
            const auto it = prop->materialSlots.find(slot.name);
            const auto& physical = it == prop->materialSlots.end() ? prop->materialId : it->second;
            if (physical != surface.physical_id)
                throw std::invalid_argument("matlib.physical: " + slot.name + " expects " +
                                            physical + " but " + slot.id + " uses " +
                                            surface.physical_id);
        }
        allowed.insert(surface.material.get());
    }
    if (lod.libraryDraws)
        return;
    const auto source = cache / "parts" / lod.source;
    const auto directory = source / lod.bindings;
    if (fs::is_symlink(source.parent_path()) || fs::is_symlink(source) || fs::is_symlink(directory))
        throw std::invalid_argument("matlib.inventory: unexpected directory link");
    auto snapshot = std::make_shared<Rendering::StaticDrawSnapshot>();
    snapshot->draws = library.LoadPart(directory / "part.lmesh", "preview", lod.bindings);
    for (const auto& draw : snapshot->draws)
        if (!allowed.contains(draw.material.get()))
            throw std::invalid_argument("matlib.bindings: undeclared material " + draw.material_id);
    lod.libraryDraws = std::move(snapshot);
}

// The pieces of every part that breaks. A cache from before pieces were compiled has none.
void AdmitFragments(BrowserKit& kit,
                    const Json& index,
                    const fs::path& cache,
                    const fs::path& registry,
                    Libraries& libraries) {
    for (const auto& [id, part] : kit.manifest.parts) {
        if (!part.prop || !part.prop->fractureSet)
            continue;
        const auto& name = part.prop->fractureGlb;
        const auto compiled = index.find(kit.manifest.glbDigests.at(name) + "/fragments");
        if (compiled == index.end())
            continue;
        const auto slots = kit.manifest.librarySlots.find(name);
        auto& pieces = kit.fragments[id];
        for (const auto& fragment : part.prop->fractureSet->fragments) {
            const auto& entry = compiled->at(fragment.id);
            const auto source = entry.at("source").get<std::string>();
            if (!Digest(source))
                throw std::invalid_argument("Invalid fragment digest of " + name);
            auto piece = Receipt(entry, kit.manifest, name, source);
            if (slots != kit.manifest.librarySlots.end())
                AdmitLibraryLod(piece, slots->second, part.prop, cache, registry, libraries);
            pieces.emplace(fragment.id, std::move(piece));
        }
    }
}

// The compiled draws of one GLB, checked against the bytes they were compiled from.
std::shared_ptr<const Rendering::StaticDrawSnapshot> CompiledDraws(const BrowserLod& lod,
                                                                   const fs::path& project) {
    if (lod.libraryDraws)
        return lod.libraryDraws;
    const auto path = project.u8string();
    auto prefab =
        Rendering::StaticPrefab::Load({path.begin(), path.end()}, lod.generation, lod.digest);
    const auto manifest =
        Read(project / ".luminumbra-author/generations" / lod.generation / "manifest.json");
    const auto inputs = Json::parse(manifest).at("input_hashes");
    if (Sha256(Bytes(manifest)) != lod.digest || inputs.at("source.glb") != lod.source ||
        inputs.at("finishes") != Sha256(Bytes(Json(lod.finishes).dump())))
        throw std::invalid_argument("Preview generation does not match this GLB and its finishes");
    Rendering::StaticScene scene;
    scene.Replace("preview", std::move(prefab), Rendering::kStaticIdentity, 0);
    return scene.Snapshot();
}

Rendering::StaticBounds Bounds(const Rendering::StaticDrawSnapshot& snapshot) {
    if (snapshot.draws.empty())
        throw std::invalid_argument("Kit LOD contains no geometry");
    auto bounds = snapshot.draws.front().world_bounds;
    for (const auto& draw : snapshot.draws) {
        for (std::size_t i = 0; i < 3; ++i) {
            bounds.minimum[i] = std::min(bounds.minimum[i], draw.world_bounds.minimum[i]);
            bounds.maximum[i] = std::max(bounds.maximum[i], draw.world_bounds.maximum[i]);
        }
    }
    return bounds;
}

std::shared_ptr<const Rendering::StaticDrawSnapshot>
ShowFinishes(const Rendering::StaticDrawSnapshot& snapshot, const BrowserLod& lod) {
    auto debug = std::make_shared<Rendering::StaticDrawSnapshot>(snapshot);
    for (auto& draw : debug->draws) {
        const auto color = KitBrowser::FinishColor(lod.finishes.at(draw.material_id));
        auto mat = std::make_shared<Rendering::StaticMaterial>();
        mat->double_sided = draw.material->double_sided;
        mat->metallic = 0;
        mat->base_color = {color.r, color.g, color.b, draw.material->base_color[3]};
        mat->emissive = {color.r, color.g, color.b};
        if (draw.material->alpha_mode == Rendering::StaticAlphaMode::Mask) {
            mat->alpha_mode = draw.material->alpha_mode;
            mat->alpha_cutoff = draw.material->alpha_cutoff;
            mat->textures[0] = draw.material->textures[0];
        }
        draw.material = std::move(mat);
    }
    return debug;
}
} // namespace

bool KitResidency::Admit(const std::string& key, const BrowserKit& kit) {
    const auto bytes = SumBytes(kit.glbBytes, kit.textureBytes);
    ++attempted.kits;
    attempted.bytes = SumBytes(attempted.bytes, bytes);
    std::string reason;
    if (loaded.kits >= maxKits)
        reason = "kit count limit";
    else if (bytes > maxKitBytes)
        reason = "per-kit byte limit";
    else if (bytes > maxBytes - loaded.bytes)
        reason = "session byte limit";
    if (!reason.empty()) {
        ++refused.kits;
        refused.bytes = SumBytes(refused.bytes, bytes);
        diagnostics.emplace(key, "Refused " + key + " (" + kit.manifest.kitId + "): " + reason);
        return false;
    }
    ++loaded.kits;
    loaded.bytes += bytes;
    peak.kits = std::max(peak.kits, loaded.kits);
    peak.bytes = std::max(peak.bytes, loaded.bytes);
    return true;
}

KitBrowser::KitBrowser(Placement callback)
    : place(std::move(callback)) {}

void KitBrowser::Load(const fs::path& library,
                      const fs::path& installed,
                      const fs::path& cache,
                      const fs::path& data) {
    const auto pins = Json::parse(Read(library / "pins.json"));
    const auto bundles = Json::parse(Read(library / "bundles.json"));
    const auto index = Json::parse(Read(cache / "index.json"));
    std::map<std::string, BrowserKit> next;
    Libraries libraries;
    const auto registry = data / "physical_materials.json";
    KitResidency report;
    report.peak = residency.peak;
    // Json objects use sorted keys. A refusal never displaces an earlier admission.
    for (const auto& [key, pin] : pins.items()) {
        const auto digest = bundles.at(key).at("sha256").get<std::string>();
        if (key.empty() || key.front() == '.' ||
            key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_.") != std::string::npos ||
            !Digest(digest))
            throw std::invalid_argument("Invalid kit key or bundle digest");
        const auto directory = installed / key / digest;
        if (!fs::exists(directory))
            continue;
        if (fs::is_symlink(installed / key) || fs::is_symlink(directory))
            throw std::invalid_argument("Unexpected kit directory link");
        BrowserKit kit;
        try {
            kit.manifest = ReadPinnedKit(directory, pin, data);
            kit.pin = pin.at("members").at("manifest.json").at("sha256").get<std::string>();
            MeasureKit(kit, cache);
        } catch (const std::invalid_argument& error) {
            throw std::invalid_argument("Kit " + key + ": " + error.what());
        }
        if (!report.Admit(key, kit))
            continue;
        for (const auto& [id, part] : kit.manifest.parts) {
            for (const auto& name : part.lodGlbs) {
                const auto slots = kit.manifest.librarySlots.find(name);
                try {
                    auto [it, inserted] = kit.lods.try_emplace(name);
                    auto& lod = it->second;
                    if (inserted)
                        lod = LodReceipt(index, kit.manifest, name);
                    if (slots != kit.manifest.librarySlots.end())
                        AdmitLibraryLod(lod, slots->second, part.prop, cache, registry, libraries);
                } catch (const std::exception& error) {
                    if (slots == kit.manifest.librarySlots.end())
                        throw;
                    throw LibraryError(key + "/" + id + " (" + name + ")", error);
                }
            }
        }
        AdmitFragments(kit, index, cache, registry, libraries);
        next.emplace(key, std::move(kit));
    }
    Clear();
    project = cache;
    kits.swap(next);
    residency = std::move(report);
}

std::shared_ptr<const Rendering::StaticDrawSnapshot>
KitBrowser::LoadLod(const std::string& key, const std::string& part, std::size_t level) const {
    const auto refusal = residency.diagnostics.find(key);
    if (refusal != residency.diagnostics.end())
        throw std::invalid_argument(refusal->second);
    const auto& kit = kits.at(key);
    const auto& entry = kit.manifest.parts.at(part);
    const auto& name = entry.lodGlbs.at(level);
    const auto& lod = kit.lods.at(name);
    if (!lod.unsupported.empty())
        throw std::invalid_argument(lod.unsupported);
    auto candidate = CompiledDraws(lod, project);
    if ((entry.held && entry.hero) || level != 0) {
        auto tagged = std::make_shared<Rendering::StaticDrawSnapshot>(*candidate);
        for (auto& draw : tagged->draws) {
            if (entry.held && entry.hero)
                draw.hero_held = true;
            if (level != 0)
                draw.lod_level = static_cast<std::uint8_t>(level);
        }
        candidate = std::move(tagged);
    }
    return candidate;
}

std::optional<KitPlacement>
KitBrowser::Part(const std::string& key, const std::string& part, const std::string& pin) const {
    if (const auto refusal = residency.diagnostics.find(key);
        refusal != residency.diagnostics.end())
        throw std::invalid_argument(refusal->second);
    const auto kit = kits.find(key);
    if (kit == kits.end() || kit->second.pin != pin)
        return std::nullopt;
    const auto entry = kit->second.manifest.parts.find(part);
    if (entry == kit->second.manifest.parts.end())
        return std::nullopt;
    const auto& known = entry->second.prop;
    if (!known)
        return std::nullopt;
    const auto& prop = *known;
    // The preview places with this seed too.
    return KitPlacement{
        key,
        kit->second.manifest.kitId,
        part,
        pin,
        Pivot(prop),
        Rendering::PlaceStaticDraws(
            *LoadLod(key, part, 0), "placed", Rendering::kStaticIdentity, 1, {prop.variation, 0}),
        prop.materialId};
}

std::shared_ptr<const Rendering::StaticDrawSnapshot> KitBrowser::LoadFragment(
    const std::string& key, const std::string& part, const std::string& fragment) const {
    const auto refusal = residency.diagnostics.find(key);
    if (refusal != residency.diagnostics.end())
        throw std::invalid_argument(refusal->second);
    const auto& kit = kits.at(key);
    const auto pieces = kit.fragments.find(part);
    if (pieces == kit.fragments.end())
        return nullptr;
    const auto& piece = pieces->second.at(fragment);
    return piece.unsupported.empty() ? CompiledDraws(piece, project) : nullptr;
}

void KitBrowser::Select(const std::string& key,
                        const std::string& part,
                        std::size_t level,
                        std::uint64_t seed) {
    auto candidate = LoadLod(key, part, level);
    const auto& entry = kits.at(key).manifest.parts.at(part);
    const auto bounds = Bounds(*candidate);
    const auto low = glm::make_vec3(bounds.minimum.data());
    const auto high = glm::make_vec3(bounds.maximum.data());
    center = (low + high) * .5;
    distance = std::max(.3, 1.4 * glm::length(high - low));
    pivot = {};
    placeable = entry.prop.has_value();
    appearance = {};
    if (entry.prop.has_value()) {
        const auto& prop = *entry.prop;
        appearance = {prop.variation, seed};
        pivot = Pivot(prop);
    }
    selectedKit = key;
    selectedPart = part;
    selectedLevel = level;
    local = std::move(candidate);
    current = {};
}

KitViewControls KitBrowser::SelectCapture(std::string_view request) {
    const auto args = Json::parse(request);
    const auto level = args.value("lod", Json(0));
    if (!level.is_number_integer() || level.get<std::uint64_t>() > 3)
        throw std::invalid_argument("Expected an integer kit LOD in [0, 3]");
    KitViewControls controls{args.value("yaw", 0.f), args.value("finish", false)};
    if (!std::isfinite(controls.yaw))
        throw std::invalid_argument("Expected a finite kit rotation");
    const auto seed = args.value("seed", Json(0u));
    if (!seed.is_number_unsigned()) {
        throw std::invalid_argument("Expected an unsigned kit instance seed");
    }
    const auto placement = args.find("placement_tick");
    if (placement != args.end() && !placement->is_number_unsigned()) {
        throw std::invalid_argument("Expected an unsigned kit placement tick");
    }
    Select(args.at("bundle").get<std::string>(),
           args.at("part").get<std::string>(),
           level.get<std::size_t>(),
           seed.get<std::uint64_t>());
    if (placeable && placement != args.end()) {
        appearance = Rendering::PropAppearance::Cosmetic(
            appearance.ranges, appearance.seed, placement->get<std::uint64_t>());
    }
    return controls;
}

void KitBrowser::ForceLod(std::size_t level) {
    const auto story = appearance.story;
    Select(selectedKit, selectedPart, level, appearance.seed);
    appearance.story = story;
}

glm::vec3 KitBrowser::FinishColor(std::string_view finish) {
    if (finish == "matte_dielectric")
        return {.3f, .9f, .45f};
    if (finish == "painted_worn_metal")
        return {1, .44f, .15f};
    if (finish == "glass")
        return {.28f, .65f, 1};
    // Stable colours for classes added to the admission table.
    std::uint32_t hash = 2166136261u;
    for (const char c : finish)
        hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
    const auto channel = [](std::uint32_t bits) {
        return .2f + static_cast<float>(bits & 255u) / 320.f;
    };
    return {channel(hash), channel(hash >> 8), channel(hash >> 16)};
}

KitPreview KitBrowser::Frame(const glm::dmat4& cameraToWorld, double yawDegrees, bool showFinish) {
    if (!Active())
        return {std::make_shared<Rendering::StaticDrawSnapshot>(), {}, {}};
    glm::dmat4 matrix{glm::dmat3(cameraToWorld)};
    matrix[3] = glm::dvec4(glm::dvec3(cameraToWorld[3]), 1);
    matrix = glm::translate(matrix, glm::dvec3(0, 0, -distance));
    matrix = glm::rotate(matrix, glm::radians(yawDegrees), glm::dvec3(0, 1, 0));
    matrix = glm::translate(matrix, -center);
    Rendering::StaticMatrix4 placement;
    std::copy_n(glm::value_ptr(matrix), placement.size(), placement.begin());
    if (current.draws && lastPlacement == placement && lastFinish == showFinish)
        return current;
    current = {};
    auto draws = Rendering::PlaceStaticDraws(*local,
                                             "preview",
                                             placement,
                                             ++revision,
                                             showFinish ? Rendering::PropAppearance{} : appearance);
    if (showFinish) {
        const auto& kit = kits.at(selectedKit);
        const auto& name = kit.manifest.parts.at(selectedPart).lodGlbs.at(selectedLevel);
        draws = ShowFinishes(*draws, kit.lods.at(name));
    }
    const auto bounds = Bounds(*draws);
    lastPlacement = placement;
    lastFinish = showFinish;
    current = {std::move(draws), bounds, glm::dvec3(matrix * glm::dvec4(pivot, 1))};
    return current;
}

bool KitBrowser::Place() {
    if (!current.draws || !CanPlace())
        return false;
    const auto& kit = kits.at(selectedKit);
    auto placement = Rendering::kStaticIdentity;
    const auto offset = current.pivot - pivot;
    placement[12] = offset.x;
    placement[13] = offset.y;
    placement[14] = offset.z;
    auto draws = Rendering::PlaceStaticDraws(*local, "placed", placement, revision, appearance);
    const auto& prop = kit.manifest.parts.at(selectedPart).prop;
    const auto material = prop ? prop->materialId : std::string{};
    if (!place({selectedKit,
                kit.manifest.kitId,
                selectedPart,
                kit.pin,
                current.pivot,
                std::move(draws),
                material}))
        return false;
    Clear();
    return true;
}

void KitBrowser::Clear() {
    local.reset();
    appearance = {};
    current = {};
    placeable = false;
    selectedKit.clear();
    selectedPart.clear();
}
} // namespace Luminumbra::Client::App
