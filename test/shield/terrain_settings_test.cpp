#include "diagnostics/TerrainAnalysis.h"
#include "world/KnobLayer.h"
#include "world/TerrainSettings.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <gtest/gtest.h>
#include <numeric>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::world;
using namespace Luminumbra::World::Analysis;
using Json = nlohmann::json;
using Metric = TerrainMetric;
const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;

Json Base() {
    std::ifstream in(root / "worlds/atlas/presets/default.json");
    return Json::parse(in);
}
Json::json_pointer Key(std::string_view path) {
    std::string key(path);
    std::replace(key.begin(), key.end(), '.', '/');
    return Json::json_pointer("/generation_params/" + key);
}

TEST(TerrainSettings, RefusesInvalidValuesBeforeAdoptingDependencies) {
    const auto base = Base();
    auto reject = [&](std::string_view path, const Json& value) {
        auto preset = base;
        preset[Key(path)] = value;
        const auto result = LoadTerrainPresetFromJson(preset, root / "data");
        EXPECT_FALSE(result.ok) << path;
        EXPECT_TRUE(result.preset_content_hash.empty());
        EXPECT_FALSE(result.params.worldgen_dependencies);
        ASSERT_FALSE(result.errors.empty());
        EXPECT_NE(result.errors.front().find(path.substr(path.find_last_of('.') + 1)),
                  std::string::npos)
            << result.errors.front();
    };
    for (const auto& spec : terrainSettings) {
        SCOPED_TRACE(spec.path);
        if (spec.kind == SettingKind::Flag || spec.kind == SettingKind::Table) {
            reject(spec.path, 2);
        } else if (spec.kind == SettingKind::Spline) {
            reject(spec.path, {{1, 0}, {-1, 0}});
            reject(spec.path, {{0, 0}, {0, 1}});
            reject(spec.path, {{0, 0}, {1, spec.high + 1}});
            reject(spec.path, {{0, 0}, {1, spec.low - 1}});
            reject(spec.path, {{0, 0}, {1, std::numeric_limits<double>::quiet_NaN()}});
            reject(spec.path, {{0, 0}, {1}});
        } else {
            reject(spec.path, spec.low - 1);
            reject(spec.path, spec.high + 1);
            reject(spec.path, std::numeric_limits<double>::infinity());
            reject(spec.path, std::numeric_limits<double>::quiet_NaN());
            if (spec.kind == SettingKind::Integer)
                reject(spec.path, 2.5);
        }
    }
    reject("features.river_pv_min", 0.2);
    reject("features.feature_cell_size", 16);
    reject("terrain.shaping", false);
    for (std::size_t i = 0; i < kKnobCount; ++i) {
        const auto path = std::string("knob_layer.knobs.") + KnobId(static_cast<Knob>(i));
        reject(path, -0.1);
        reject(path, 1.1);
        auto knobs = NeutralKnobVector();
        for (float value : {-0.1f,
                            1.1f,
                            std::numeric_limits<float>::quiet_NaN(),
                            std::numeric_limits<float>::infinity()}) {
            knobs[i] = value;
            EXPECT_THROW((void)ApplyKnobLayer(base, knobs), std::invalid_argument);
        }
    }
}

TEST(TerrainSettings, ClimateAndDensityErrorsDoNotCreateCatchAllBiomes) {
    auto data = Json::parse(std::ifstream(root / "data/common/atlas_biomes.json"));
    const auto load = [&](const Json& fixture) {
        return World::BiomeTable::Load("fixture.json", [&](const auto&, std::string& bytes) {
            bytes = fixture.dump();
            return true;
        });
    };
    ASSERT_TRUE(load(data).ok());
    for (auto field : {"erosion", "continentalness", "peaks_valleys", "temperature", "humidity"}) {
        for (const auto& range :
             {Json{-.5, -.5}, Json{.5, -.5}, Json{0, 2}, Json{-2, .1}, Json{0}}) {
            auto broken = data;
            broken["biomes"][0]["climate"][field] = range;
            const auto result = load(broken);
            EXPECT_FALSE(result.ok());
            ASSERT_FALSE(result.errors().empty());
            EXPECT_NE(result.errors().front().find(field), std::string::npos);
        }
    }
    data["biomes"][0]["vegetation"]["density"] = 1.1;
    EXPECT_FALSE(load(data).ok());
}

TEST(TerrainSettings, HardAndNarrowMouthsOpenSolidGroundWithoutOverflow) {
    auto base = Base();
    auto& features = base["generation_params"]["features"];
    features["surface_break_density"] = 1;
    features["cave_threshold"] = 1.0;
    for (double width : {0., 1e-20, 3.}) {
        features["carve_smoothness"] = width;
        const auto loaded = LoadTerrainPresetFromJson(base, root / "data");
        ASSERT_TRUE(loaded.ok);
        Generator generator(nullptr, nullptr, loaded.params, seeds.front());
        for (int i = -3; i <= 3; ++i) {
            const auto opening = generator.SurfaceBreakInCell(i, 0);
            ASSERT_TRUE(opening.found);
            const auto h = generator.GetTerrainHeightAt(opening.x, opening.z);
            const auto d = generator.get_density_at({opening.x, h - 0.5f, opening.z});
            EXPECT_TRUE(std::isfinite(d));
            EXPECT_GT(d, 0);
        }
    }
}

TEST(TerrainSettings, EveryPresetPreservesItsOwnNeutralControls) {
    for (const auto& file : std::filesystem::directory_iterator(root / "worlds/atlas/presets")) {
        if (file.path().extension() != ".json")
            continue;
        SCOPED_TRACE(file.path().filename().string());
        const auto baseline = Json::parse(std::ifstream(file.path()));
        EXPECT_EQ(ApplyKnobLayer(baseline, NeutralKnobVector()),
                  ResolveTerrainPresetDefaults(baseline));
        for (std::size_t i = 0; i < kKnobCount; ++i) {
            for (float t : {0.f, .25f, .49f, .51f, .75f, 1.f}) {
                auto vector = NeutralKnobVector();
                vector[i] = t;
                auto applied = ResolveKnobLayer(baseline, vector, {});
                if (!baseline.at(Key("features.caves_enabled")).get<bool>()) {
                    EXPECT_EQ(applied.at(Key("features.cave_frequency")),
                              baseline.at(Key("features.cave_frequency")));
                }
                auto result = LoadTerrainPresetFromJson(applied, root / "data");
                ASSERT_TRUE(result.ok)
                    << semanticSettings[i].path << " " << t << " " << result.errors.front();
            }
        }
    }
}

TEST(TerrainSettings, RiverTerraceReconciliationRunsAfterOverrides) {
    const auto data = root / "data";
    const Json stepped =
        Json::parse(std::ifstream(root / "worlds/atlas/presets/stepped_rivers.json"));
    // Forward: a Rivers-off advanced override after the knob layer must clear the
    // terraces so the result still loads instead of refusing on
    // "river_terrace_step_m needs rivers_enabled".
    const auto rivers_off = ResolveKnobLayer(
        stepped, NeutralKnobVector(), {{"features.rivers_enabled", "false", "bool"}});
    EXPECT_FALSE(rivers_off.at(Key("features.rivers_enabled")).get<bool>());
    EXPECT_EQ(rivers_off.at(Key("features.river_terrace_step_m")).get<double>(), 0.0);
    const auto off_result = LoadTerrainPresetFromJson(rivers_off, data);
    ASSERT_TRUE(off_result.ok) << off_result.errors.front();

    // Reverse: a wetness knob that turns rivers off, followed by a Rivers-on
    // override, must keep the terraces (reconcile runs after the overlay, so the
    // terrace step is never zeroed on this path).
    auto knobs = NeutralKnobVector();
    knobs[static_cast<std::size_t>(Knob::Wetness)] = 0.2f;
    const auto rivers_on =
        ResolveKnobLayer(stepped, knobs, {{"features.rivers_enabled", "true", "bool"}});
    EXPECT_TRUE(rivers_on.at(Key("features.rivers_enabled")).get<bool>());
    EXPECT_GT(rivers_on.at(Key("features.river_terrace_step_m")).get<double>(), 0.0);
    const auto on_result = LoadTerrainPresetFromJson(rivers_on, data);
    ASSERT_TRUE(on_result.ok) << on_result.errors.front();
}

// Fixed fixtures isolate the response from downstream clipping, saturated
// masks and unrelated fields. Only the selected path changes within a sweep.
Json Fixture(const TerrainSetting& spec) {
    Json base = Base();
    auto& g = base["generation_params"];
    auto& t = g["terrain"];
    auto& f = g["features"];
    t["hydro"]["enabled"] = spec.path.starts_with("terrain.hydro.");
    if (spec.metric == Metric::Revision) {
        t["height_offset"] = 45;
        f["cliff_threshold"] = -0.8;
    }
    if (spec.metric == Metric::Spread || spec.metric == Metric::Detail) {
        t["height_offset"] = 0;
        t["island_mask_enabled"] = false;
        t["shaping"] = Json::object();
        t["shaping"]["domain_warp_amplitude"] = 0;
        g["biomes"]["relief_enabled"] = false;
        for (auto name :
             {"rivers_enabled", "lakes_enabled", "cliffs_enabled", "surface_breaks_enabled"})
            f[name] = false;
    }
    // Crease controls only act with their amplitude on; terracing, carving and
    // spawn masks are off so the response is the crease term itself.
    if (spec.path.find("ridge_") != std::string_view::npos ||
        spec.path.find("gorge_") != std::string_view::npos ||
        spec.path == "terrain.shaping.crease_onset") {
        t["island_mask_enabled"] = false;
        t["shaping"] = Json::object();
        t["shaping"]["domain_warp_amplitude"] = 0;
        t["shaping"]["continental_spline"] = Json::array({{-1, 40}, {1, 40}});
        g["biomes"]["relief_enabled"] = false;
        for (auto name :
             {"rivers_enabled", "lakes_enabled", "cliffs_enabled", "surface_breaks_enabled"})
            f[name] = false;
        if (!spec.path.starts_with("terrain.shaping.gorge_"))
            t["shaping"]["ridge_amplitude"] = 120;
        if (!spec.path.starts_with("terrain.shaping.ridge_"))
            t["shaping"]["gorge_depth"] = 60;
    }
    if (spec.path.starts_with("features.lake")) {
        f["lake_threshold"] = -0.15;
        f["rivers_enabled"] = false;
    }
    if (spec.path.starts_with("features.river")) {
        f["river_pv_max"] = spec.path == "features.river_pv_min" ? 1.0 : -0.6;
        f["lakes_enabled"] = false;
    }
    if (spec.path.starts_with("features.cliff"))
        f["cliff_threshold"] = 0;
    if (spec.path.starts_with("terrain.shaping.crown")) {
        base["schema_rev"] = 10;
        auto& shaping = t["shaping"];
        if (spec.path != "terrain.shaping.crown_height_m")
            shaping["crown_height_m"] = 80;
        if (spec.path != "terrain.shaping.crown_start")
            shaping["crown_start"] = 0.1;
    }
    if (spec.path.starts_with("features.river_terrace")) {
        base["schema_rev"] = 10;
        f["rivers_enabled"] = true;
        if (spec.path != "features.river_terrace_step_m")
            f["river_terrace_step_m"] = 8;
        if (spec.path != "features.river_terrace_min_influence")
            f["river_terrace_min_influence"] = 0.05;
    }
    if (spec.path.starts_with("terrain.hydro.")) {
        t["island_mask_enabled"] = false;
        t["hydro"]["talus_height"] = 0.5;
        t["hydro"]["rain_per_sweep"] = 0.06;
    }
    if (spec.metric == Metric::Opening || spec.metric == Metric::Sites ||
        spec.metric == Metric::Radius) {
        f["feature_cell_size"] = 96;
        f["max_feature_radius"] = 12;
        f["surface_break_density"] = 0.8;
        f["cave_threshold"] = 0.25;
    }
    return base;
}

using Observations = std::vector<double>;
Observations Observe(const Json& preset, Metric metric, int seed) {
    const auto data = root / "data";
    const auto loaded = metric == Metric::Culture
                            ? LoadTerrainPresetFromJson(
                                  preset,
                                  data,
                                  "terrain_settings",
                                  World::ReadWorldgenSymlinkStatus,
                                  [&](const std::filesystem::path& path, std::string& bytes) {
                                      if (path.lexically_relative(data) == "common/cultures.json") {
                                          bytes = R"({
                            "schema": "luminumbra.culture_table.v1",
                            "cultures": [{"key": "atlas", "structures": {}, "props": [], "items": []}],
                            "bindings": [
                              {"biome": "alpine", "culture": "atlas"},
                              {"biome": "desert", "culture": "atlas"},
                              {"biome": "wetland", "culture": "atlas"},
                              {"biome": "tundra", "culture": "atlas"},
                              {"biome": "badlands", "culture": "atlas"},
                              {"biome": "highlands", "culture": "atlas"},
                              {"biome": "woodland", "culture": "atlas"},
                              {"biome": "strand", "culture": "atlas"},
                              {"biome": "plains", "culture": "atlas"}
                            ]
                          })";
                                          return true;
                                      }
                                      return World::ReadWorldgenFile(path, bytes);
                                  })
                            : LoadTerrainPresetFromJson(preset, data);
    if (!loaded.ok)
        throw std::runtime_error(loaded.errors.at(0));
    Generator w(nullptr, nullptr, loaded.params, seed);
    Observations samples;
    if (metric == Metric::Structures) {
        std::size_t count = 0;
        for (const auto& pool : w.structure_pools())
            count += World::SitesInArea(pool, seed, -512, -512, 512, 512).size();
        return {static_cast<double>(count)};
    }
    if (metric == Metric::Sites || metric == Metric::Radius || metric == Metric::Opening) {
        const int span = static_cast<int>(1024.0f / loaded.params.feature_cell_size);
        for (int i = -span; i < span; ++i)
            for (int j = -span; j < span; ++j) {
                const auto cell = w.SurfaceBreakInCell(i, j);
                if (!cell.found)
                    continue;
                if (metric == Metric::Opening) {
                    const float h = w.GetTerrainHeightAt(cell.x, cell.z);
                    for (float depth : {0.5f, 5.0f, 12.0f})
                        samples.push_back(w.get_density_at({cell.x, h - depth, cell.z}));
                } else
                    samples.push_back(cell.radius);
            }
        if (metric == Metric::Sites)
            return {static_cast<double>(samples.size())};
        return samples;
    }
    std::vector<Vec3> points;
    for (int i = 0; i < 32; ++i)
        for (int j = 0; j < 32; ++j) {
            const float x = static_cast<float>(i * 13 + 1), z = static_cast<float>(j * 15 + 2);
            const float h = w.GetTerrainHeightAt(x, z);
            if (!std::isfinite(h))
                throw std::domain_error("invalid height");
            switch (metric) {
                case Metric::Spread:
                    samples.push_back(h * h);
                    break;
                case Metric::Detail:
                    samples.push_back(std::abs(2 * h - w.GetTerrainHeightAt(x - 1, z) -
                                               w.GetTerrainHeightAt(x + 1, z)));
                    break;
                case Metric::Climate:
                    samples.push_back(w.BiomeIdAt(x, z));
                    break;
                case Metric::Culture:
                    samples.push_back(w.CultureAt(x, z) != nullptr ? 1.0 : 0.0);
                    break;
                case Metric::Mask:
                    samples.push_back(w.SampleWorldGenLayers({x, h, z}).island_mask);
                    break;
                case Metric::River:
                    samples.push_back(w.RiverInfluenceAt(x, z) > 0);
                    break;
                case Metric::Water:
                    samples.push_back(std::max(0.0f, w.WaterLevelAt(x, z) - h));
                    break;
                case Metric::Air:
                case Metric::Cave: {
                    const float d = w.get_density_at({x, h - 40, z});
                    if (!std::isfinite(d))
                        throw std::domain_error("invalid density");
                    samples.push_back(metric == Metric::Air ? static_cast<double>(d > 0)
                                                            : std::max(0.0f, d));
                    break;
                }
                case Metric::Erosion: {
                    float raw = 0;
                    w.ComputeShapedHeightsAtPositions(&x, &z, 1, &raw, false);
                    samples.push_back(std::abs(h - raw));
                    break;
                }
                case Metric::Revision:
                    points.push_back({x, 44.0f, z});
                    break;
                case Metric::Height:
                    samples.push_back(h);
                    break;
                default:
                    throw std::logic_error("unmeasured setting");
            }
        }
    if (metric == Metric::Revision) {
        std::vector<u32> materials(points.size());
        w.ClassifyVertexMaterials(points.data(), points.size(), materials.data());
        samples.assign(materials.begin(), materials.end());
    }
    return samples;
}

double Mean(const Observations& values) {
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

bool Responds(const std::vector<Observations>& sweep, Response direction) {
    for (const auto& row : sweep)
        if (row.empty() ||
            !std::all_of(row.begin(), row.end(), [](double v) { return std::isfinite(v); }))
            return false;
    const double sign = direction == Response::Down ? -1 : 1;
    for (std::size_t i = 1; i < sweep.size(); ++i) {
        const auto& prev = sweep[i - 1];
        const auto& next = sweep[i];
        if (direction == Response::Distribution) {
            if (prev.size() != next.size())
                return false;
            double delta = 0;
            for (std::size_t j = 0; j < prev.size(); ++j)
                delta += std::abs(prev[j] - next[j]);
            if (delta < 1e-5)
                return false;
        } else if (sign * (Mean(next) - Mean(prev)) < -1e-5)
            return false;
    }
    return direction == Response::Distribution ||
           sign * (Mean(sweep.back()) - Mean(sweep.front())) > 1e-5;
}

TEST(TerrainSettings, DetectsDeadInvertedAndNonFiniteResponses) {
    EXPECT_FALSE(Responds({{1}, {1}}, Response::Distribution));
    EXPECT_FALSE(Responds({{1}, {1}}, Response::Up));
    EXPECT_FALSE(Responds({{2}, {1}}, Response::Up));
    EXPECT_FALSE(Responds({{1}, {2}}, Response::Down));
    EXPECT_FALSE(Responds({{1}, {std::numeric_limits<double>::infinity()}}, Response::Up));
    EXPECT_TRUE(Responds({{1}, {2}}, Response::Up));
}

TEST(TerrainSettings, AllRawControlsMoveGeneratedFields) {
    for (auto spec : terrainSettings) {
        SCOPED_TRACE(spec.path);
        const auto base = Fixture(spec);
        if (spec.path == "features.river_pv_min")
            spec.high = .99;
        if (spec.path == "features.river_pv_max")
            spec.low = -0.99;
        std::vector<Observations> sweep;
        for (int step = 0; step <= 2; ++step) {
            if (step == 1 && (spec.kind == SettingKind::Flag || spec.kind == SettingKind::Table))
                continue;
            auto preset = base;
            auto& field = preset[Key(spec.path)];
            const double v = std::lerp(spec.low, spec.high, step * 0.5);
            switch (spec.kind) {
                case SettingKind::Table:
                    field = step
                                ? (spec.path == "biomes.culture_table" ? "common/cultures.json"
                                                                       : "common/atlas_biomes.json")
                                : "";
                    break;
                case SettingKind::Integer:
                    field = static_cast<int>(v);
                    break;
                case SettingKind::Real:
                    field = v;
                    break;
                case SettingKind::Flag:
                    field = step != 0;
                    break;
                case SettingKind::Spline:
                    field = {{-1, v}, {1, v}};
                    break;
            }
            auto& row = sweep.emplace_back();
            for (int seed : seeds) {
                const auto obs = Observe(preset, spec.metric, seed);
                row.insert(row.end(), obs.begin(), obs.end());
            }
        }
        EXPECT_TRUE(Responds(sweep, spec.direction))
            << Mean(sweep.front()) << " -> " << Mean(sweep[1]) << " -> " << Mean(sweep.back());
    }
}

TEST(TerrainSettings, SemanticControlsPreserveNeutralAndMoveGeneratedFields) {
    const auto base = Base();
    EXPECT_EQ(ApplyKnobLayer(base, NeutralKnobVector()), base);
    static_assert(std::size(semanticSettings) == kKnobCount);
    for (std::size_t i = 0; i < kKnobCount; ++i) {
        SCOPED_TRACE(KnobId(static_cast<Knob>(i)));
        const auto& spec = semanticSettings[i];
        EXPECT_EQ(spec.path, KnobId(static_cast<Knob>(i)));
        std::vector<Observations> sweep;
        for (float v : {0.0f, 0.5f, 1.0f}) {
            auto knobs = NeutralKnobVector();
            knobs[i] = v;
            const auto preset = ApplyKnobLayer(base, knobs);
            auto& row = sweep.emplace_back();
            for (int seed : seeds) {
                auto obs = Observe(preset, spec.metric, seed);
                row.insert(row.end(), obs.begin(), obs.end());
            }
        }
        EXPECT_TRUE(Responds(sweep, spec.direction))
            << Mean(sweep[0]) << " " << Mean(sweep[1]) << " " << Mean(sweep[2]);
    }
}

// Crease relief: ridge belts raise and gorges lower the shaped height, never the
// other way round, and both are exactly absent while their amplitude is zero.
Json CreaseFixture(double ridge, double gorge) {
    auto preset = Base();
    auto& g = preset["generation_params"];
    auto& t = g["terrain"];
    t["island_mask_enabled"] = false;
    t["hydro"]["enabled"] = false;
    t["shaping"] = Json::object();
    t["shaping"]["domain_warp_amplitude"] = 0;
    t["shaping"]["continental_spline"] = Json::array({{-1, 60}, {1, 60}});
    t["shaping"]["ridge_amplitude"] = ridge;
    t["shaping"]["gorge_depth"] = gorge;
    t["shaping"]["ridge_width"] = 0.6;
    t["shaping"]["gorge_width"] = 0.5;
    t["shaping"]["crease_onset"] = -1;
    g["biomes"]["relief_enabled"] = false;
    for (auto name :
         {"rivers_enabled", "lakes_enabled", "cliffs_enabled", "surface_breaks_enabled"})
        g["features"][name] = false;
    return preset;
}

// Every public way to ask for one shaped height. They must agree to the bit.
enum class HeightPath {
    Batch,      // one position-array call, hydro stage skipped
    BatchHydro, // the same call with the hydro stage on (a no-op in these presets)
    Singles,    // the position-array call, one position at a time
    Scalar,     // GetTerrainHeightAt
    CoarseFull, // GetTerrainHeightAtCoarse, step 1
    CoarseWide  // GetTerrainHeightAtCoarse, step 8 (no rivers here)
};
constexpr auto kHeightPaths = std::to_array<HeightPath>({HeightPath::Batch,
                                                         HeightPath::BatchHydro,
                                                         HeightPath::Singles,
                                                         HeightPath::Scalar,
                                                         HeightPath::CoarseFull,
                                                         HeightPath::CoarseWide});

std::vector<float> ShapedHeights(const Json& preset, int seed, HeightPath path) {
    const auto loaded = LoadTerrainPresetFromJson(preset, root / "data");
    if (!loaded.ok)
        throw std::runtime_error(loaded.errors.at(0));
    Generator w(nullptr, nullptr, loaded.params, seed);
    std::vector<float> xs, zs;
    for (int i = 0; i < 40; ++i)
        for (int j = 0; j < 40; ++j) {
            xs.push_back(static_cast<float>(i * 97 - 1900));
            zs.push_back(static_cast<float>(j * 89 - 1700));
        }
    std::vector<float> out(xs.size());
    switch (path) {
        case HeightPath::Batch:
            w.ComputeShapedHeightsAtPositions(xs.data(), zs.data(), xs.size(), out.data(), false);
            break;
        case HeightPath::BatchHydro:
            w.ComputeShapedHeightsAtPositions(xs.data(), zs.data(), xs.size(), out.data(), true);
            break;
        case HeightPath::Singles:
            for (std::size_t i = 0; i < xs.size(); ++i)
                w.ComputeShapedHeightsAtPositions(&xs[i], &zs[i], 1, &out[i], false);
            break;
        case HeightPath::Scalar:
            for (std::size_t i = 0; i < xs.size(); ++i)
                out[i] = w.GetTerrainHeightAt(xs[i], zs[i]);
            break;
        case HeightPath::CoarseFull:
        case HeightPath::CoarseWide:
            for (std::size_t i = 0; i < xs.size(); ++i)
                out[i] = w.GetTerrainHeightAtCoarse(
                    xs[i], zs[i], path == HeightPath::CoarseFull ? 1 : 8);
            break;
    }
    return out;
}

TEST(TerrainSettings, CreaseReliefRaisesRidgesAndCutsGorgesOnly) {
    for (int seed : seeds) {
        const auto flat = ShapedHeights(CreaseFixture(0, 0), seed, HeightPath::Batch);
        const auto ridged = ShapedHeights(CreaseFixture(180, 0), seed, HeightPath::Batch);
        const auto cut = ShapedHeights(CreaseFixture(0, 90), seed, HeightPath::Batch);
        float max_rise = 0, max_cut = 0;
        for (std::size_t i = 0; i < flat.size(); ++i) {
            EXPECT_GE(ridged[i], flat[i]);
            EXPECT_LE(cut[i], flat[i]);
            max_rise = std::max(max_rise, ridged[i] - flat[i]);
            max_cut = std::max(max_cut, flat[i] - cut[i]);
        }
        // Crest and floor must actually be reached somewhere, and not exceeded.
        EXPECT_GT(max_rise, 0.5f * 180);
        EXPECT_LE(max_rise, 180.0f + 1e-3f);
        EXPECT_GT(max_cut, 0.5f * 90);
        EXPECT_LE(max_cut, 90.0f + 1e-3f);
    }
}

TEST(TerrainSettings, CreaseReliefSaddlesAndFordsLowerTheCrestOnly) {
    const int seed = seeds.front();
    const auto flat = ShapedHeights(CreaseFixture(0, 0), seed, HeightPath::Batch);
    auto sharp = CreaseFixture(180, 0);
    auto saddled = sharp;
    saddled["generation_params"]["terrain"]["shaping"]["ridge_variation"] = 0.8;
    const auto a = ShapedHeights(sharp, seed, HeightPath::Batch);
    const auto b = ShapedHeights(saddled, seed, HeightPath::Batch);
    double lost = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_LE(b[i], a[i] + 1e-4f);
        EXPECT_GE(b[i], flat[i] - 1e-4f);
        lost += a[i] - b[i];
    }
    EXPECT_GT(lost, 1.0);
}

TEST(TerrainSettings, CreaseReliefHeightPathsAreBitIdentical) {
    const auto bits = [](float v) {
        return std::bit_cast<std::uint32_t>(v);
    };
    for (int seed : seeds) {
        const auto preset = CreaseFixture(160, 70);
        const auto off = ShapedHeights(CreaseFixture(0, 0), seed, HeightPath::Batch);
        const auto batch = ShapedHeights(preset, seed, HeightPath::Batch);
        // The control must be doing something at these positions, or the parity is empty.
        std::size_t moved = 0;
        for (std::size_t i = 0; i < batch.size(); ++i)
            moved += batch[i] != off[i];
        EXPECT_GT(moved, batch.size() / 10) << seed;
        for (const auto path : kHeightPaths) {
            const auto other = ShapedHeights(preset, seed, path);
            ASSERT_EQ(batch.size(), other.size());
            for (std::size_t i = 0; i < batch.size(); ++i)
                EXPECT_EQ(bits(batch[i]), bits(other[i]))
                    << "seed " << seed << " position " << i << " path " << static_cast<int>(path);
        }
    }
}

// Switched off, the control must leave every height path agreeing bit for bit with a world whose
// control fields are inert. Both sides share the combine code, so this cannot see a regression
// that only flips the sign of a zero height (adding +0.0f to -0.0f); the guard on that is the
// `crease != 0.0f` branch in CombineShapedHeightSample.
TEST(TerrainSettings, CreaseReliefOffLeavesEveryPathUntouchedByTheTerm) {
    const auto bits = [](float v) {
        return std::bit_cast<std::uint32_t>(v);
    };
    const int seed = seeds.front();
    const auto zero_ridge = CreaseFixture(0, 0);
    auto inert = zero_ridge;
    auto& shaping = inert["generation_params"]["terrain"]["shaping"];
    shaping["ridge_frequency"] = 0.004;
    shaping["ridge_variation"] = 0.9;
    shaping["gorge_frequency"] = 0.003;
    shaping["gorge_variation"] = 0.9;
    shaping["crease_onset"] = 0.5;
    for (const auto path : kHeightPaths) {
        const auto a = ShapedHeights(zero_ridge, seed, path);
        const auto b = ShapedHeights(inert, seed, path);
        for (std::size_t i = 0; i < a.size(); ++i)
            EXPECT_EQ(bits(a[i]), bits(b[i])) << static_cast<int>(path) << " " << i;
    }
}

TEST(TerrainSettings, CreaseSteepnessIndexWarnsPastTheLimitAndStillLoads) {
    const auto count = [](const world::TerrainPresetLoadResult& loaded) {
        return std::count_if(loaded.warnings.begin(), loaded.warnings.end(), [](const auto& w) {
            return w.find("will be") != std::string::npos;
        });
    };
    // 100 m * 0.0012 / 0.6 = 0.2 and 50 m * 0.001 / 0.5 = 0.1: inside the limit.
    auto preset = CreaseFixture(100, 50);
    auto& shaping = preset["generation_params"]["terrain"]["shaping"];
    shaping["ridge_frequency"] = 0.0012;
    shaping["gorge_frequency"] = 0.001;
    auto quiet = LoadTerrainPresetFromJson(preset, root / "data");
    ASSERT_TRUE(quiet.ok);
    EXPECT_EQ(count(quiet), 0);
    EXPECT_LT(world::CreaseSlopeIndex(100, 0.0012f, 0.6f), world::kCreaseSlopeIndexWarn);

    // 300 m * 0.004 / 0.1 = 12: the ridge warns, the gorge (index 0.1) does not.
    shaping["ridge_amplitude"] = 300;
    shaping["ridge_frequency"] = 0.004;
    shaping["ridge_width"] = 0.1;
    auto ridge = LoadTerrainPresetFromJson(preset, root / "data");
    ASSERT_TRUE(ridge.ok);
    EXPECT_EQ(count(ridge), 1);
    // A refusal would break settings sweeps; the extreme is allowed and carried through.
    EXPECT_EQ(ridge.params.ridge_amplitude, 300.0f);

    // 150 m * 0.01 / 0.05 = 30 on the gorge as well: two warnings.
    shaping["gorge_depth"] = 150;
    shaping["gorge_frequency"] = 0.01;
    shaping["gorge_width"] = 0.05;
    EXPECT_EQ(count(LoadTerrainPresetFromJson(preset, root / "data")), 2);

    // Off terms never warn, however steep the other fields would make them.
    shaping["ridge_amplitude"] = 0;
    shaping["gorge_depth"] = 0;
    EXPECT_EQ(count(LoadTerrainPresetFromJson(preset, root / "data")), 0);
}

TEST(TerrainSettings, CreaseReliefIsRefusedBeforeTheClimateRevision) {
    auto preset = CreaseFixture(100, 0);
    preset["generation_params"]["terrain"]["surface_sampling_revision"] = 2;
    preset["schema_rev"] = 8;
    const auto refused = LoadTerrainPresetFromJson(preset, root / "data");
    EXPECT_FALSE(refused.ok);
    preset["generation_params"]["terrain"]["shaping"]["ridge_amplitude"] = 0;
    const auto accepted = LoadTerrainPresetFromJson(preset, root / "data");
    EXPECT_TRUE(accepted.ok) << (accepted.errors.empty() ? "" : accepted.errors.front());
}
} // namespace
