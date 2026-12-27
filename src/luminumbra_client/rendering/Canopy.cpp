#include "Canopy.h"

#include "ImpostorCoverage.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/core/FilesystemPath.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;
using Authoring::Detail::Sha256;
void Require(bool ok, const std::string& reason) {
    if (!ok)
        throw std::invalid_argument("canopy " + reason);
}

float Number(const Json& value) {
    Require(value.is_number(), "expected number");
    const float n = value.get<float>();
    Require(std::isfinite(n) && n >= 0, "invalid magnitude");
    return n;
}

std::string Id(const Json& value) {
    Require(value.is_string(), "expected text");
    const auto name = value.get<std::string>();
    Require(!name.empty() && name.size() <= 64 && name[0] >= 'a' && name[0] <= 'z' &&
                name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") ==
                    std::string::npos,
            "invalid id");
    return name;
}
} // namespace

std::string Canopy::Key(std::size_t role) {
    return TreeMeshPrefix() + roles.at(role) + ".lmesh";
}

Canopy Canopy::Compile(std::string_view document,
                       std::string_view expectedSha256,
                       const Client::App::WorldContentKit& kit,
                       const Client::App::PartSounds& sounds,
                       const std::filesystem::path& directory) try {
    Canopy tree;
    tree.digest = Sha256({reinterpret_cast<const std::uint8_t*>(document.data()), document.size()});
    Require(tree.digest == expectedSha256, "digest mismatch");
    std::vector<std::set<std::string>> objects;
    const auto data =
        Json::parse(document, [&](int depth, Json::parse_event_t event, const Json& v) {
            Require(depth <= 8, "nesting");
            if (event == Json::parse_event_t::object_start)
                objects.emplace_back();
            if (event == Json::parse_event_t::object_end)
                objects.pop_back();
            if (event == Json::parse_event_t::key)
                Require(objects.back().insert(v.get<std::string>()).second, "duplicate key");
            return true;
        });
    // A tree without a rustle leaves out both sound members. One of them alone is malformed.
    const bool audible = data.contains("sound_part");
    Require(audible == data.contains("sound_id"), "sound binding");
    Require(document.find('\0') == std::string_view::npos && data.size() == (audible ? 11u : 9u) &&
                data.at("schema") == "luminumbra.canopy.v1" && data.at("kit_id") == kit.kitId,
            "schema or kit");
    for (const auto* version : {"material_version", "acoustic_version"})
        Require(data.at(version).is_number_unsigned() && data.at(version) == 1, "version");
    tree.part = Id(data.at("part"));
    const auto donor = [&](const std::string& part) {
        Require(kit.parts.contains(part) && sounds.contains(part), "missing sound");
        auto sound = sounds.at(part);
        Require(sound.soundId == kit.parts.at(part).soundId &&
                    sound.acousticClass == Client::App::AcousticClass::Rustle &&
                    !sound.event.empty(),
                "sound binding");
        // The loop spans the three mesh levels and atlas regardless of the donor's LOD count.
        sound.lodCount = kTreeLodCount;
        return sound;
    };
    if (audible) {
        tree.sound = donor(Id(data.at("sound_part")));
        Require(tree.sound.soundId == Id(data.at("sound_id")), "sound binding");
    }
    const auto& pools = kit.variations.canopy;
    if (const auto found = pools.find(tree.part); found != pools.end()) {
        tree.variation = found->second;
        for (const auto& member : tree.variation->pool) {
            Require(kit.parts.contains(member.part), "unknown variation part");
            tree.variationSounds.push_back(audible ? donor(member.part) : Client::App::PartSound{});
        }
    }
    const auto& atlas = data.at("atlas");
    const bool capped = atlas.contains("max_distance_m");
    if (capped) {
        tree.impostorRange = Number(atlas.at("max_distance_m"));
        Require(tree.impostorRange > 0, "impostor range");
    }
    Require(atlas.size() == (capped ? 6u : 5u) && atlas.at("grid").is_number_unsigned() &&
                atlas.at("grid") >= 2 && atlas.at("grid") <= kImpostorMaxGrid &&
                atlas.at("tile_px").is_number_unsigned() && atlas.at("tile_px") > 0 &&
                atlas.at("tile_px") <= kImpostorMaxAtlasSide / atlas.at("grid").get<int>(),
            "grid");
    tree.grid = {atlas.at("grid").get<int>(), atlas.at("tile_px").get<int>()};
    Require(atlas.at("center_m").is_array() && atlas.at("center_m").size() == 3, "center");
    const auto center = atlas.at("center_m").get<std::array<float, 3>>();
    tree.center = {center[0], center[1], center[2]};
    tree.radius = Number(atlas.at("radius_m"));
    const auto& wind = data.at("wind");
    Require(wind.size() == 3 && Number(wind.at("root_m")) == 0, "root");
    tree.windStrength = Number(wind.at("strength"));
    tree.windBound = Number(wind.at("max_displacement_m"));
    std::ifstream views(directory / "views.alpha", std::ios::binary);
    const auto side = static_cast<std::size_t>(tree.grid.gridResolution * tree.grid.tileResolution);
    tree.reference.resize(side * side);
    views.read(reinterpret_cast<char*>(tree.reference.data()),
               static_cast<std::streamsize>(tree.reference.size()));
    Require(views && views.peek() == std::char_traits<char>::eof() &&
                atlas.at("views_sha256") == Sha256(tree.reference),
            "views digest");
    std::set<std::string> stems;
    const auto& stemOf = data.at("roles");
    const bool joined = !stemOf.contains(roles[1]);
    Require(stemOf.size() == roles.size() - (joined ? 1 : 0), "role count");
    for (const auto* role : roles)
        if (stemOf.contains(role))
            Require(stems.insert(Id(stemOf.at(role))).second, "duplicate role");
    const auto& levels = data.at("levels");
    Require(levels.is_array() && levels.size() == 4, "level count");
    tree.lod = {true,
                Number(levels.at(1).at("switch_m")),
                Number(levels.at(2).at("switch_m")),
                Number(levels.at(3).at("switch_m"))};
    Require(Number(levels.at(0).at("switch_m")) == 0, "initial switch");
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& level = levels.at(i);
        Require(level.size() == (i == 3 ? 4u : 5u) && level.at("level").is_number_unsigned() &&
                    level.at("level") == i && level.at("triangles").is_number_unsigned() &&
                    level.at("triangles") <= 12000,
                "contiguous levels and triangle budget");
        tree.deviation[i] = Number(level.at("max_deviation_m"));
        tree.triangles[i] = level.at("triangles").get<std::size_t>();
        if (i == 3)
            break;
        for (std::size_t j = 0; j < roles.size(); ++j) {
            if (!stemOf.contains(roles[j]))
                continue;
            const auto stem = Id(stemOf.at(roles[j]));
            const auto path = directory / (stem + "_" + std::to_string(i) + ".lmesh");
            auto payload = MeshLoader::Read(path);
            Require(payload != nullptr,
                    "missing " + Filesystem::GenericUtf8PathString(path.filename()));
            // Ignore mutable header bounds. The pinned sphere is checked
            // against every referenced vertex and shared by all roles.
            payload->boundingSphere = glm::vec4(tree.center, tree.radius);
            tree.meshes[i][j] = std::move(*payload);
        }
    }
    tree.CheckLevels();
    for (std::size_t i = 0; i < tree.meshes.size(); ++i) {
        std::vector<std::uint8_t> bytes;
        const auto append = [&](const auto& values) {
            const auto* begin = reinterpret_cast<const std::uint8_t*>(values.data());
            bytes.insert(bytes.end(), begin, begin + std::span(values).size_bytes());
        };
        for (const auto& mesh : tree.meshes[i]) {
            append(mesh.vertices);
            append(mesh.indices);
            if (!mesh.wind.empty())
                append(mesh.wind);
            if (!mesh.growthOrder.empty()) {
                append(mesh.growthOrder);
            }
        }
        Require(levels.at(i).at("mesh_sha256") == Sha256(bytes),
                "mesh digest LOD" + std::to_string(i));
    }
    tree.MeasureQuad();
    return tree;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

std::size_t Canopy::draws() const {
    std::size_t levels = 1;
    for (std::size_t i = 1; i < meshes.size(); ++i)
        levels += deviation[i] != deviation[i - 1];
    std::size_t parts = 0;
    for (std::size_t role = 0; role < roles.size(); ++role)
        parts += has(role);
    return parts * levels + 1;
}

void Canopy::CheckForest(std::span<const std::shared_ptr<const Canopy>> trees) {
    std::size_t total = 0;
    std::string each;
    for (const auto& tree : trees) {
        total += tree->draws();
        each += (each.empty() ? "" : ", ") + tree->part + " " + std::to_string(tree->draws());
    }
    Require(total <= kForestDraws,
            "forest needs " + std::to_string(total) + " draws, more than the limit of " +
                std::to_string(kForestDraws) + " (" + each +
                "); use fewer variants, or join the branches to the trunk mesh");
}

void Canopy::MeasureQuad() {
    // A shared quad must cover every LOD0 projection. Project the same
    // vertices and camera bases as the baker once, retaining one extra
    // texel for bilinear filtering. The sphere remains the culling bound.
    glm::vec2 extent(0);
    for (int j = 0; j < grid.gridResolution; ++j) {
        for (int i = 0; i < grid.gridResolution; ++i) {
            const auto d = OctaTileDirection(i, j, grid);
            const glm::vec3 view(d.x, d.y, d.z);
            const auto basis = OctaTileUp(d);
            const glm::vec3 axis(basis.x, basis.y, basis.z);
            const auto right = glm::normalize(glm::cross(axis, view));
            const auto up = glm::cross(view, right);
            for (const auto& mesh : meshes.front()) {
                for (const auto& vertex : mesh.vertices) {
                    const auto offset = vertex.pos - center;
                    const glm::vec2 projected(glm::dot(offset, right), glm::dot(offset, up));
                    extent = glm::max(extent, glm::abs(projected));
                }
            }
        }
    }
    quadExtent =
        glm::min(glm::vec2(1), extent / radius + 2.f / static_cast<float>(grid.tileResolution));
}

void Canopy::CheckLevels() const {
    constexpr std::array<std::size_t, 3> limits{12000, 6000, 2000};
    const std::array<float, 4> distances{0, lod.lod1Distance, lod.lod2Distance, lod.lod3Distance};
    Require(triangles.back() == 2, "impostor triangles");
    Require(deviation.front() == 0 && radius > 0, "reference");
    for (std::size_t i = 0; i < distances.size(); ++i) {
        const auto label = " LOD" + std::to_string(i);
        if (i > 0) {
            Require(distances[i] > distances[i - 1], "switch order" + label);
            Require(deviation[i] >= deviation[i - 1], "error order" + label);
            // Pinhole projection at 1080 rows and 60 degrees vertical FOV.
            const double error = deviation[i] + (i == 3 ? windBound : 0);
            Require(error * 540 * std::sqrt(3.) / distances[i] <= 2, "projected error" + label);
            Require(triangles[i] <= triangles[i - 1], "triangle order" + label);
        }
        if (i == 3)
            break;
        std::size_t count = 0;
        double maxSway = 0;
        bool grounded = false;
        for (std::size_t role = 0; role < meshes[i].size(); ++role) {
            const auto& mesh = meshes[i][role];
            if (role == 1 && !has(role)) {
                Require(mesh.indices.empty() && mesh.vertices.empty(), "partial branches" + label);
                continue;
            }
            Require(mesh.wind.empty() == meshes.front()[role].wind.empty() &&
                        (mesh.wind.empty() || mesh.wind.size() == mesh.vertices.size()),
                    "inconsistent wind stream" + label);
            const bool growth = !mesh.growthOrder.empty();
            Require(growth == !meshes.front()[role].growthOrder.empty() &&
                        (!growth || mesh.growthOrder.size() == mesh.wind.size()),
                    "inconsistent growth stream" + label);
            Require(!mesh.indices.empty() && mesh.indices.size() % 3 == 0,
                    "partial triangle" + label);
            count += mesh.indices.size() / 3;
            Require(count <= limits[i] && mesh.vertices.size() <= mesh.indices.size(),
                    "triangle budget" + label);
            for (const auto index : mesh.indices) {
                Require(index < mesh.vertices.size(), "index range" + label);
                const auto& v = mesh.vertices[index];
                const auto p = v.pos;
                Require(std::isfinite(glm::dot(v.norm, v.norm)) && glm::dot(v.norm, v.norm) > 0 &&
                            std::isfinite(v.uv.x) && std::isfinite(v.uv.y),
                        "vertex attributes" + label);
                Require(glm::distance(p, center) <= radius, "atlas bounds" + label);
                double amplitude = p.y * (.06 + .025);
                if (!mesh.wind.empty()) {
                    const auto& w = mesh.wind[index];
                    amplitude = (.060 * w[0] + .018 * w[1] + .007 * w[2]) / 255.;
                }
                if (role == 0 && p.y == 0 && amplitude == 0)
                    grounded = true;
                maxSway = std::max(maxSway, amplitude);
            }
        }
        Require(grounded, "root" + label);
        // The authored amplitudes sum to .085 m. Legacy sway uses the same
        // sum per metre of height. Both displace Z by 0.6 times X.
        Require(maxSway * windStrength * std::hypot(1., .6) <= windBound, "wind bound" + label);
        Require(count == triangles[i], "compiled count" + label);
    }
}

double Canopy::CheckViews(std::span<const std::uint8_t> rgba, std::size_t level) const {
    return CheckViews(rgba, level, reference);
}

double Canopy::CheckViews(std::span<const std::uint8_t> rgba,
                          std::size_t level,
                          std::span<const std::uint8_t> expectedAlpha) const {
    const int width = grid.gridResolution * grid.tileResolution;
    const auto coverage = MeasureImpostorCoverage(rgba, width, width, grid.gridResolution);
    Require(coverage.usable(), coverage.status());
    Require(level < triangles.size() && expectedAlpha.size() == rgba.size() / 4, "view dimensions");
    const auto side = static_cast<std::size_t>(width);
    const auto tile = static_cast<std::size_t>(grid.tileResolution);
    double worst = 1;
    for (std::size_t y = 0; y < side; y += tile) {
        for (std::size_t x = 0; x < side; x += tile) {
            std::size_t intersection = 0, combined = 0, vertical = 0, horizontal = 0;
            for (std::size_t v = 0; v < tile; ++v) {
                for (std::size_t u = 0; u < tile; ++u) {
                    const auto at = (y + v) * side + x + u;
                    const bool sample = rgba[at * 4 + 3] >= 128;
                    const bool expected = expectedAlpha[at] >= 128;
                    combined += sample || expected;
                    intersection += sample && expected;
                    vertical += sample && expectedAlpha[(y + tile - 1 - v) * side + x + u] >= 128;
                    horizontal += sample && expectedAlpha[(y + v) * side + x + tile - 1 - u] >= 128;
                }
            }
            const double iou = static_cast<double>(intersection) / static_cast<double>(combined);
            Require(iou >= .90 && intersection >= vertical && intersection >= horizontal,
                    "silhouette LOD" + std::to_string(level) + " tile (" +
                        std::to_string(x / tile) + "," + std::to_string(y / tile) + ") IoU " +
                        std::to_string(iou));
            worst = std::min(worst, iou);
        }
    }
    return worst;
}

double Canopy::CheckSwitch(std::span<const std::uint8_t> nearMask,
                           std::span<const std::uint8_t> farMask,
                           std::size_t level) const {
    const auto tile = static_cast<std::size_t>(grid.tileResolution);
    const auto width = tile * static_cast<std::size_t>(grid.gridResolution);
    Require(level >= 1 && level <= 3 && tile && nearMask.size() == width * width &&
                farMask.size() == nearMask.size(),
            "switch dimensions");
    const std::array<float, 4> distances{0, lod.lod1Distance, lod.lod2Distance, lod.lod3Distance};
    // Bound the symmetric silhouette distance using the nearest pixel present
    // on both sides. Manhattan distance is conservative for Euclidean error.
    // Two linear sweeps per tile prevent matches across adjacent view cells.
    std::vector<int> distance(tile * tile);
    int worst = 0;
    for (std::size_t y = 0; y < width; y += tile) {
        for (std::size_t x = 0; x < width; x += tile) {
            std::size_t intersection = 0, combined = 0;
            for (std::size_t i = 0; i < distance.size(); ++i) {
                const auto at = (y + i / tile) * width + x + i % tile;
                const bool a = nearMask[at] >= 128, b = farMask[at] >= 128;
                intersection += a && b;
                combined += a || b;
                int d = a && b ? 0 : static_cast<int>(2 * tile);
                if (i >= tile)
                    d = std::min(d, distance[i - tile] + 1);
                if (i % tile)
                    d = std::min(d, distance[i - 1] + 1);
                distance[i] = d;
            }
            Require(combined && intersection * 10 >= combined * 9, "switch silhouette");
            for (std::size_t i = distance.size(); i-- > 0;) {
                auto& d = distance[i];
                if (i + tile < distance.size())
                    d = std::min(d, distance[i + tile] + 1);
                if (i % tile + 1 < tile)
                    d = std::min(d, distance[i + 1] + 1);
                const auto at = (y + i / tile) * width + x + i % tile;
                if (nearMask[at] >= 128 || farMask[at] >= 128)
                    worst = std::max(worst, d);
            }
        }
    }
    const double metres = 2. * radius * worst / static_cast<double>(tile);
    const double pixels =
        (metres + (level == 3 ? windBound : 0)) * 540 * std::sqrt(3.) / distances[level];
    Require(pixels <= 2,
            "projected error LOD" + std::to_string(level) + " px " + std::to_string(pixels));
    return pixels;
}
} // namespace Luminumbra::Rendering
