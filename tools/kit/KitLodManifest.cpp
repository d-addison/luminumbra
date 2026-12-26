#include "KitLod.h"

#include "luminumbra_client/app/WorldContentKit.h"
#include "luminumbra_client/rendering/TreeLod.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Luminumbra::Kit {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Client::App::KitGlbs;
using Client::App::KitPart;
using Client::App::LoadAssetKit;
using Client::App::WorldContentKit;
using Payloads = std::map<std::string, std::vector<std::uint8_t>>;

void ReportError(std::string_view error) {
    std::cerr << error << '\n';
    if (error.find("plant.order_compressed") != std::string_view::npos) {
        std::cerr << "Keep growing stages uncompressed in one embedded GLB buffer without "
                     "EXT_meshopt_compression.\n";
    } else if (error.find("glb.escaped_") != std::string_view::npos) {
        std::cerr << "Write plant property names and semantic values literally.\n";
    } else if (error.find("plant.order_") != std::string_view::npos) {
        std::cerr << "Only plant_growth with grows: true requires _GROWTH_ORDER on every "
                     "primitive. Supply one unnormalized FLOAT SCALAR per POSITION, "
                     "finite and in [0, 1]. Omit it everywhere else.\n";
    }
}

std::vector<std::uint8_t> Read(const fs::path& path) {
    const auto size = fs::file_size(path);
    std::vector<std::uint8_t> bytes(size);
    std::ifstream in(path, std::ios::binary);
    if (bytes.empty() ||
        !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
        throw std::runtime_error("kit.lod.read: " + path.string());
    return bytes;
}

void CheckDirect(const fs::path& path) {
#ifdef _WIN32
    // NTFS junctions are reparse points, too.
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw std::invalid_argument("kit.lod.link");
    }
#else
    if (fs::is_symlink(path)) {
        throw std::invalid_argument("kit.lod.link");
    }
#endif
}

fs::path PlantMemberPath(const fs::path& root, const fs::path& input) {
    // Identify the ancestor by directory identity, even if the caller used
    // different drive or parent casing. Inspect links before resolving them.
    fs::path member;
    auto current = fs::absolute(input);
    for (;;) {
        CheckDirect(current);
        if (fs::equivalent(current, root)) {
            break;
        }
        const auto leaf = current.filename();
        if (current == current.root_path() || leaf == "..") {
            throw std::invalid_argument("GLB is missing from the kit inventory " + input.string());
        }
        if (leaf != ".") {
            member = member.empty() ? leaf : leaf / member;
        }
        current = current.parent_path();
    }
#ifdef _WIN32
    // Kit inventory names admit only lowercase ASCII. Confirm the spelling
    // still addresses the same file on case-sensitive Windows directories.
    auto name = member.generic_string();
    for (auto& c : name) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    member = name;
    auto declared = root;
    for (const auto& component : member) {
        declared /= component;
        CheckDirect(declared);
    }
#endif
    const auto resolved = fs::canonical(input);
    if (!fs::is_regular_file(resolved) || !fs::equivalent(root / member, resolved)) {
        throw std::invalid_argument("kit.lod.inventory");
    }
    return member;
}

// Use the v2 entry point and its canonical pin. Inventory comes from the verified
// snapshot directory, never paths taken from an unvalidated JSON document.
WorldContentKit Load(const fs::path& source,
                     const std::string& pin,
                     const std::string& registry,
                     Payloads& payloads) {
    const auto materials = Materials::PhysicalMaterialRegistry::LoadFile(registry);
    KitGlbs glbs;
    std::string manifest;
    std::uintmax_t remaining = 512u * 1024u * 1024u;
    for (const auto& entry : fs::recursive_directory_iterator(source)) {
        CheckDirect(entry.path());
        if (entry.is_directory())
            continue;
        if (!entry.is_regular_file() || entry.file_size() > remaining)
            throw std::invalid_argument("kit.lod.inventory");
        remaining -= entry.file_size();
        const auto name = entry.path().lexically_relative(source).generic_string();
        if (name == "manifest.json") {
            const auto bytes = Read(entry.path());
            manifest.assign(bytes.begin(), bytes.end());
        } else {
            auto& bytes = payloads[name];
            bytes = Read(entry.path());
            glbs.emplace(name, bytes);
        }
    }
    return LoadAssetKit(manifest, glbs, pin, {[&](std::string_view id) {
                            return materials.Find(id) != nullptr;
                        }});
}

Json CompilePart(const Payloads& payloads,
                 const fs::path& destination,
                 const std::string& id,
                 const KitPart& part,
                 const MeshCompiler& compile) {
    if (!part.plantGrowth && (!part.prop || part.prop->morph)) {
        throw std::invalid_argument("kit.lod.static: expected a static prop or plant " + id);
    }

    // Authored levels are a validated contiguous prefix. Never attempt to
    // simplify to their budgets, even speculatively, or fall back on a bad GLB.
    LodBuild build;
    build.firstGenerated = part.lodGlbs.size();
    build.pixelLimit = part.LodPixelLimit();
    for (const auto& deviation : part.maxDeviationM)
        if (deviation)
            build.authoredDeviationM = *deviation;
    const auto base = id + ".lmesh";
    Json rows = Json::array();
    const auto count = std::max(build.levels.size(), build.firstGenerated);
    for (std::size_t level = 0; level < count; ++level) {
        const auto name = Rendering::LodMeshPath(base, static_cast<int>(level));
        const auto path = destination / name;
        const bool generated = level >= build.firstGenerated;
        const auto& glb = part.lodGlbs[generated ? 0 : level];
        LodBuild authored;
        if (!generated) {
            authored.firstGenerated = authored.levels.size();
            auto& job = level ? authored : build;
            job.source = payloads.at(glb);
            job.streams.growth = part.plantGrowth && part.plantGrowth->grows;
            if (!compile(glb, path.string(), true, &job))
                throw std::invalid_argument("kit.lod.compile: " + glb);
            if (level && authored.authoredWind != build.authoredWind)
                throw std::invalid_argument("kit.lod.wind: inconsistent _WIND on " + glb);
            if (level)
                build.levels[level] = authored.levels[0];
        }
        const auto& measurement = !generated && level ? authored.levels[0] : build.levels[level];
        const auto cap = part.TriangleLimit(level);
        if (measurement.triangles > cap || (level == 4 && measurement.triangles == 0))
            throw std::invalid_argument("triangle budget exceeded " + id + " LOD" +
                                        std::to_string(level) + " limit " + std::to_string(cap));
        Json row = {{"level", level},
                    {"mesh", name},
                    {"generated", generated},
                    {"material_glb", glb},
                    {"triangles", measurement.triangles},
                    {"sha256", Authoring::Detail::Sha256(Read(path))}};
        if (level == 0) {
            row["detail_role"] = part.held ? "held" : "placed";
            row["detail_tier"] = part.hero ? "hero" : "default";
        }
        if (!generated && part.maxDeviationM.at(level))
            row["max_deviation_m"] = *part.maxDeviationM.at(level);
        if (generated) {
            row["generator_version"] = 3;
            row["max_deviation_m"] = measurement.maxDeviationM;
            row["error_ppm"] = measurement.errorPpm;
            for (const auto& draw : measurement.draws)
                row["draws"].push_back({{"index_end", draw.indexEnd}, {"material", draw.material}});
        } else if (part.maxDeviationM[level]) {
            row["max_deviation_m"] = *part.maxDeviationM[level];
        }
        rows.push_back(std::move(row));
    }
    return rows;
}
} // namespace

bool LoadPlantMember(const std::string& input,
                     const std::string& manifest,
                     std::vector<std::uint8_t>& storage,
                     LodBuild& build) try {
    CheckDirect(manifest);
    const auto documentPath = fs::canonical(manifest);
    const auto root = documentPath.parent_path();
    const auto name = PlantMemberPath(root, input);
    const auto document = Read(documentPath);
    storage = Read(root / name);
    build.streams.growth = Client::App::ValidatePlantMember(
        {reinterpret_cast<const char*>(document.data()), document.size()},
        name.generic_string(),
        storage);
    build.source = storage;
    return true;
} catch (const std::exception& error) {
    ReportError(error.what());
    return false;
}

bool CompileKit(const std::string& source,
                const std::string& destination,
                const std::string& pin,
                const std::string& registry,
                bool withLibrary,
                const MeshCompiler& compile) try {
    Payloads payloads;
    const auto kit = Load(source, pin, registry, payloads);
    if (withLibrary && std::ranges::none_of(kit.parts, [](const auto& entry) {
            return entry.second.plantGrowth.has_value();
        })) {
        throw std::invalid_argument("--kit-manifest with --matlib requires plant_growth");
    }
    fs::create_directories(destination);
    if (!fs::is_empty(destination))
        throw std::invalid_argument("kit.lod.output: use a fresh directory");
    Json document = {
        {"schema", "luminumbra.kit_lods.v1"}, {"kit_id", kit.kitId}, {"asset_kit_sha256", pin}};
    for (const auto& [id, part] : kit.parts)
        document["parts"][id] = CompilePart(payloads, destination, id, part, compile);
    std::ofstream out(fs::path(destination) / "kit.lods.json", std::ios::binary);
    out << document.dump() << '\n';
    out.close();
    if (!out)
        throw std::runtime_error("kit.lod.write: cannot write compiled manifest");
    return true;
} catch (const std::exception& error) {
    ReportError(error.what());
    return false;
}
} // namespace Luminumbra::Kit
