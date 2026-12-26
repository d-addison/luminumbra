#include "LodVisual.h"

#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "rendering/MeshLod.h"
#include "rendering/static_scene/MaterialLibrary.h"
#include <luminumbra/rendering/StaticRenderer.h>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Luminumbra::Kit {
namespace {
using namespace Rendering;
using Json = nlohmann::json;
using Snapshot = std::shared_ptr<const StaticDrawSnapshot>;
using Mask = std::vector<std::uint8_t>;
constexpr int kSize = 512;
constexpr int kRgbPerPixel = 4;

Snapshot Authored(const Json& row) {
    const auto& prefab = row.at("prefab");
    const auto asset = StaticPrefab::Load(prefab.at("project").get<std::string>(),
                                          prefab.at("generation").get<std::string>(),
                                          prefab.at("digest").get<std::string>());
    StaticScene scene;
    scene.Replace("part", asset, kStaticIdentity, 0);
    return scene.Snapshot();
}

// Generated meshes have baked node transforms and contiguous per-draw vertex
// blocks. Bind each block to its original LOD0 material, including cutouts.
Snapshot
Generated(const std::filesystem::path& work, const Json& row, const StaticDrawSnapshot& base) {
    const auto path = work / row.at("mesh").get<std::string>();
    std::ifstream stream(path, std::ios::binary);
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    Authoring::LMeshHeader header{};
    stream.read(reinterpret_cast<char*>(&header), sizeof(header));
    const auto count = header.vertexCount;
    const auto indices = header.indexCount;
    if (!count || count > 4'000'000 || indices != row.at("triangles").get<std::size_t>() * 3 ||
        !indices || indices > 12'000'000) {
        throw std::runtime_error("invalid generated mesh extent");
    }
    // LMSH, LMS5 and LMS6 share the same geometry offsets. Wind and growth
    // streams after the indices are inactive in the still studio scene.
    static_assert(sizeof(StaticVertex) == 32);
    std::vector<StaticVertex> vertices(count);
    stream.read(reinterpret_cast<char*>(vertices.data()),
                static_cast<std::streamsize>(sizeof(StaticVertex) * count));
    auto scene = std::make_shared<StaticDrawSnapshot>();
    std::uint32_t cursor = 0;
    for (const auto& range : row.at("draws")) {
        const auto end = range.at("index_end").get<std::uint32_t>();
        if (end <= cursor || end > indices || end % 3 != 0) {
            throw std::runtime_error("invalid generated draw range");
        }
        auto mesh = std::make_shared<StaticMesh>();
        mesh->identity = path.filename().string() + "/" + std::to_string(cursor);
        mesh->indices.resize(end - cursor);
        stream.read(reinterpret_cast<char*>(mesh->indices.data()),
                    static_cast<std::streamsize>(sizeof(std::uint32_t) * mesh->indices.size()));
        const auto [lo, hi] = std::ranges::minmax(mesh->indices);
        if (hi >= count) {
            throw std::runtime_error("invalid generated mesh index");
        }
        mesh->vertices.assign(vertices.begin() + lo, vertices.begin() + hi + 1);
        for (auto& index : mesh->indices) {
            index -= lo;
        }
        const auto id = range.at("material_id").get<std::string>();
        const auto source = std::ranges::find(base.draws, id, &StaticDraw::material_id);
        if (source == base.draws.end()) {
            throw std::runtime_error("missing LOD0 material " + id);
        }
        auto& draw = scene->draws.emplace_back();
        draw.key = {"part", "generated", cursor};
        draw.mesh = mesh;
        draw.material_id = id;
        draw.material = source->material;
        if (range.at("baked_uv").get<bool>()) {
            auto material = std::make_shared<StaticMaterial>(*source->material);
            for (auto& binding : material->textures) {
                binding.offset = {0, 0};
                binding.scale = {1, 1};
                binding.rotation = 0;
            }
            draw.material = material;
        }
        draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        cursor = end;
    }
    if (cursor != indices) {
        throw std::runtime_error("incomplete generated mesh");
    }
    if (header.magic == Authoring::kLMeshGrowthMagic) {
        stream.seekg(static_cast<std::streamoff>(sizeof(Authoring::WindWeights) * count),
                     std::ios::cur);
        std::vector<float> orders(count);
        stream.read(reinterpret_cast<char*>(orders.data()),
                    static_cast<std::streamsize>(sizeof(float) * count));
        if (!std::ranges::all_of(orders, Authoring::ValidGrowthOrder) ||
            stream.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("invalid generated growth stream");
        }
    }
    return scene;
}

// The maximum distance from any foreground pixel in a to the nearest one in b.
// Two raster sweeps give exact distances in square pixels (8-neighbour steps).
// A completely missing counterpart receives the full frame width.
int DirectedDistance(const Mask& a, const Mask& b) {
    std::vector<int> distance(b.size(), kSize);
    const auto sweep = [&](int step) {
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                const auto offset = static_cast<std::size_t>(y * kSize + x);
                const auto i = step > 0 ? offset : b.size() - 1 - offset;
                auto& d = distance[i];
                if (b[i]) {
                    d = 0;
                    continue;
                }
                const auto visit = [&](int delta) {
                    const int neighbor = static_cast<int>(i) - step * delta;
                    d = std::min(d, 1 + distance[static_cast<std::size_t>(neighbor)]);
                };
                if (x > 0) {
                    visit(1);
                }
                if (y > 0) {
                    visit(kSize);
                    if (x > 0) {
                        visit(kSize + 1);
                    }
                    if (x + 1 < kSize) {
                        visit(kSize - 1);
                    }
                }
            }
        }
    };
    sweep(1);
    sweep(-1);
    int result = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i]) {
            result = std::max(result, distance[i]);
        }
    }
    return result;
}

struct Difference {
    int silhouette = 0;
    int mismatch = 0;
    int coverage = 0;
    double rgb = 0;

    double Severity() const {
        return std::max(static_cast<double>(silhouette * kRgbPerPixel), rgb);
    }
};

Difference Measure(const StaticFrame& base, const StaticFrame& lod) {
    Difference result;
    std::uint64_t sum = 0;
    int common = 0;
    for (std::size_t i = 0; i < base.coverage8.size(); ++i) {
        result.coverage += base.coverage8[i];
        if (base.coverage8[i] != lod.coverage8[i]) {
            ++result.mismatch;
        } else if (base.coverage8[i]) {
            ++common;
            for (std::size_t c = 0; c < 3; ++c) {
                const auto p = 4 * i + c;
                const int delta = int(base.rgba8[p]) - int(lod.rgba8[p]);
                sum += static_cast<unsigned>(std::abs(delta));
            }
        }
    }
    if (result.mismatch) {
        result.silhouette = std::max(DirectedDistance(base.coverage8, lod.coverage8),
                                     DirectedDistance(lod.coverage8, base.coverage8));
    }
    if (common) {
        result.rgb = static_cast<double>(sum) / (3 * common);
    }
    return result;
}

bool HasGlass(const Snapshot& scene) {
    return std::ranges::any_of(scene->draws, [](const StaticDraw& draw) {
        return draw.material->alpha_mode == StaticAlphaMode::Blend;
    });
}

StaticFrame Capture(StaticRenderer& renderer,
                    const RenderView& view,
                    const Snapshot& scene,
                    const StaticFrame& background) {
    auto frame = renderer.Render(view, scene);
    if (frame.draw_count != scene->draws.size()) {
        throw std::runtime_error("incomplete LOD draw");
    }
    // Transparent surfaces contribute colour but leave depth clear.
    if (!background.rgba8.empty()) {
        for (std::size_t i = 0; i < frame.coverage8.size(); ++i) {
            for (std::size_t c = 0; c < 3; ++c) {
                const auto p = 4 * i + c;
                if (std::abs(int(frame.rgba8[p]) - int(background.rgba8[p])) > 1) {
                    frame.coverage8[i] = 1;
                }
            }
        }
    }
    return frame;
}

struct Angle {
    int azimuth;
    int elevation;
};
constexpr auto kViews = std::to_array<Angle>(
    {{0, 0}, {60, 0}, {120, 0}, {180, 0}, {240, 0}, {300, 0}, {0, 60}, {180, -60}});

struct Camera {
    glm::dvec3 center;
    double radius;
    int limit;

    Json Compare(StaticRenderer& renderer,
                 const Snapshot& base,
                 const Snapshot& lod,
                 const Json& row) const {
        RenderViewDescription camera;
        camera.width = camera.height = kSize;
        camera.near_plane = .001;
        camera.far_plane = 1.e5;
        const auto projection =
            glm::perspectiveRH_ZO(glm::radians(60.0), 1.0, camera.far_plane, camera.near_plane);
        const auto live = LodView::FromProjection(kSize, static_cast<float>(projection[1][1]));
        const auto error = row.value("max_deviation_m", 0.0);
        const bool measured = error > 0;
        const float switchDistance =
            live.switch_distance(static_cast<float>(error), static_cast<float>(limit));
        const double distance = measured ? static_cast<double>(switchDistance) : 3 * radius;
        if (!std::isfinite(distance) || distance <= 0) {
            throw std::runtime_error("unrepresentable LOD switch distance");
        }

        std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
        const bool glass = HasGlass(base) || HasGlass(lod);
        const auto empty = std::make_shared<StaticDrawSnapshot>();
        Json views = Json::array();
        std::size_t worst = 0;
        double severity = -1;
        double rgb = 0;
        int silhouette = 0;
        int coverage = 0;
        for (const auto angle : kViews) {
            const double a = glm::radians(double(angle.azimuth));
            const double e = glm::radians(double(angle.elevation));
            const glm::dvec3 axis(
                std::sin(a) * std::cos(e), std::sin(e), std::cos(a) * std::cos(e));
            const auto matrix =
                glm::lookAtRH(center + axis * distance, center, glm::dvec3(0, 1, 0));
            std::copy_n(glm::value_ptr(matrix), 16, camera.view.begin());
            ++camera.revision;
            const auto view = RenderView::Validate(camera);
            StaticFrame background;
            if (glass) {
                background = renderer.Render(view, empty);
            }
            const auto reference = Capture(renderer, view, base, background);
            const auto candidate = Capture(renderer, view, lod, background);
            const auto diff = Measure(reference, candidate);
            if (diff.Severity() > severity) {
                worst = views.size();
                severity = diff.Severity();
            }
            rgb = std::max(rgb, diff.rgb);
            silhouette = std::max(silhouette, diff.silhouette);
            coverage += diff.coverage;
            views.push_back({{"azimuth", angle.azimuth},
                             {"elevation", angle.elevation},
                             {"reference_pixels", diff.coverage},
                             {"mask_xor_pixels", diff.mismatch},
                             {"silhouette_px", diff.silhouette},
                             {"rgb_mae", diff.rgb}});
        }
        return {{"level", row.at("level")},
                {"generated", row.at("generated")},
                {"max_deviation_m", row.value("max_deviation_m", Json(nullptr))},
                {"distance_m", distance},
                {"distance_source", measured ? "switch" : "reference_fit"},
                {"silhouette_px", silhouette},
                {"rgb_mae", rgb},
                {"worst_view", worst},
                {"views", std::move(views)},
                {"passed", coverage > 0 && severity <= limit * kRgbPerPixel}};
    }
};
} // namespace

void CompareLods(const std::string& root, const std::filesystem::path& work) {
    std::ifstream input(work / "visual-input.json");
    const auto job = Json::parse(input);
    const auto& rows = job.at("rows");
    const auto& first = rows.at(0);
    const auto sphere = job.at("sphere").get<std::array<double, 4>>();
    const int limit = Rendering::LodPixelLimit(first.at("detail_role") == "held",
                                               first.at("detail_tier") == "hero");
    const Camera camera{glm::make_vec3(sphere.data()), sphere[3], limit};
    Rendering::StaticRenderer renderer(root, true);
    std::optional<MaterialLibrary> library;
    const auto load = [&](const Json& row) -> Snapshot {
        if (!row.contains("bindings")) {
            return Authored(row);
        }
        if (!library) {
            const auto& pack = job.at("matlib");
            library = MaterialLibrary::Load(pack.at("directory").get<std::string>(),
                                            pack.at("pin").get<std::string>(),
                                            pack.at("registry").get<std::string>());
        }
        auto scene = std::make_shared<StaticDrawSnapshot>();
        scene->draws = library->LoadPart(work / row.at("mesh").get<std::string>(),
                                         "part",
                                         row.at("bindings").get<std::string>());
        return scene;
    };
    const auto base = load(first);
    Json report{{"height", kSize},
                {"fov_y_deg", 60},
                {"pixel_limit", limit},
                {"rgb_mae_limit", limit * kRgbPerPixel}};
    for (std::size_t i = 1; i < rows.size(); ++i) {
        const auto& row = rows.at(i);
        const auto lod = row.at("generated").get<bool>() && !row.contains("bindings")
                             ? Generated(work, row, *base)
                             : load(row);
        report["levels"].push_back(camera.Compare(renderer, base, lod, row));
    }
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(work / "visual-output.json");
    output << report.dump() << '\n';
    output.close();
}
} // namespace Luminumbra::Kit
