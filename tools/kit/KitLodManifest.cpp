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

namespace Luminumbra::Kit {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Client::App::KitGlbs;
using Client::App::KitPart;
using Client::App::LoadAssetKit;
using Client::App::WorldContentKit;
using Payloads = std::map<std::string, std::vector<std::uint8_t>>;

std::vector<std::uint8_t> Read(const fs::path& path) {
    const auto size = fs::file_size(path);
    std::vector<std::uint8_t> bytes(size);
    std::ifstream in(path, std::ios::binary);
    if (bytes.empty() ||
        !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
        throw std::runtime_error("kit.lod.read: " + path.string());
    return bytes;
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
        if (entry.is_symlink())
            throw std::invalid_argument("kit.lod.link");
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
                 MeshCompiler compile) {
    if (!part.prop.has_value() || part.prop->morph)
        throw std::invalid_argument("kit.lod.static: expected a static prop " + id);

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

bool CompileKit(const std::string& source,
                const std::string& destination,
                const std::string& pin,
                const std::string& registry,
                MeshCompiler compile) try {
    Payloads payloads;
    const auto kit = Load(source, pin, registry, payloads);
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
    std::cerr << error.what() << '\n';
    return false;
}
} // namespace Luminumbra::Kit
