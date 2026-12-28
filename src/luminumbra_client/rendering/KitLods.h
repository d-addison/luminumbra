#pragma once

#include "MeshLod.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace Luminumbra::Rendering {

// The mesh preparation queue has one active reader. Cache both hits and
// misses by resolved directory for its lifetime. Only copy numeric metadata
// across to the render thread, never follow a path supplied by the manifest.
class KitLods {
public:
    std::optional<MeshLodChain> find(const std::filesystem::path& mesh) {
        const auto directory = mesh.parent_path();
        auto [it, inserted] = directories.try_emplace(directory);
        if (inserted)
            it->second = read(directory / "kit.lods.json");
        const auto found = it->second.find(Filesystem::GenericUtf8PathString(mesh.filename()));
        if (found == it->second.end())
            return std::nullopt;
        return found->second;
    }

private:
    using Parts = std::map<std::string, MeshLodChain>;
    std::map<std::filesystem::path, Parts> directories;

    static Parts read(const std::filesystem::path& path) {
        Filesystem::ContentInput input(path, std::ios::binary);
        if (!input)
            return {};
        input.seekg(0, std::ios::end);
        const auto bytes = input.tellg();
        if (bytes <= 0 || bytes > 16 * 1024 * 1024)
            return {};
        input.seekg(0);
        Parts parts;
        try {
            const auto doc = nlohmann::json::parse(input);
            if (doc.at("schema") != "luminumbra.kit_lods.v1" || !doc.at("parts").is_object())
                return {};
            for (const auto& [id, rows] : doc.at("parts").items()) {
                MeshLodChain chain;
                if (!rows.is_array() || rows.empty() || rows.size() > chain.deviation.size()) {
                    continue;
                }
                const auto base = id + ".lmesh";
                chain.held = rows.front().value("detail_role", "placed") == "held";
                chain.hero = rows.front().value("detail_tier", "default") == "hero";
                float previous = 0;
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    const auto& row = rows.at(i);
                    if (row.at("level") != i ||
                        row.at("mesh") != LodMeshPath(base, static_cast<int>(i)))
                        return {};
                    const float error = row.value("max_deviation_m", 0.f);
                    if (i && error > 0) {
                        if (!std::isfinite(error) || error < previous)
                            return {};
                        chain.deviation[i] = error;
                        previous = error;
                    }
                }
                if (chain.held || (previous > 0 && rows.size() == chain.deviation.size())) {
                    parts.emplace(base, chain);
                }
            }
        } catch (const nlohmann::json::exception&) {
            return {};
        }
        return parts;
    }
};

} // namespace Luminumbra::Rendering
