#include "EcotopePreview.h"

#include "../authoring/KitJson.h"
#include "../core/DeterministicMath.h"
#include "../core/FilesystemPath.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace Luminumbra::World {
namespace {
using namespace Authoring::KitJson;
using luminumbra::mods::ModTier;
using Kind = PreviewLayer::Kind;
constexpr auto cell = EcotopePlacement::cellMetres;
static_assert(EcotopePlacement::candidatesPerCell <= 64);

std::string Read(const std::filesystem::path& path) {
    std::string bytes;
    Require(ReadWorldgenFile(path, bytes),
            "cannot read " + Filesystem::GenericUtf8PathString(path));
    return bytes;
}

std::vector<PreviewSite> Evaluate(const EcotopeRules& rules,
                                  EcotopeWindow window,
                                  const EcotopeSampler& sample,
                                  std::uint64_t seed) {
    std::vector<PreviewSite> sites;
    auto server = rules.server(seed, rules.clientSourceWindow(window), sample);
    server.observe([&](const EcotopeSite& site, std::size_t rule) {
        // Keep halo sources available to the client but outside the visible footprint.
        if (site.x >= window.cellX * cell && site.x < (window.cellX + window.width) * cell &&
            site.z >= window.cellZ * cell && site.z < (window.cellZ + window.height) * cell)
            sites.push_back({site, rule, true});
    });
    while (!server.done())
        server.step();
    auto client = rules.client(seed, window, sample, server.result().authority);
    client.observe(
        [&](const EcotopeSite& site, std::size_t rule) { sites.push_back({site, rule, false}); });
    while (!client.done())
        client.step();
    return sites;
}

std::vector<std::string> LowerGraphs(std::span<const EcotopeGraph> graphs) {
    Require(!graphs.empty() && graphs.size() <= 64, "expected 1 to 64 ecotope graphs");
    std::vector<std::string> irFiles;
    irFiles.reserve(graphs.size());
    for (const auto& graph : graphs) {
        irFiles.push_back(graph.compileToIr());
    }
    return irFiles;
}

bool SameCanonicalFiles(std::span<const std::string> a, std::span<const std::string> b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
}

std::vector<PreviewLayer> Layers(const EcotopeRules& rules, const std::vector<PreviewLayer>& old) {
    constexpr auto passes = std::to_array<const char*>(
        {"Authored", "Infrastructure", "Trees", "Vignettes", "Dependents", "Ground cover"});
    std::map<std::pair<Kind, std::string>, std::uint64_t> groups;
    std::size_t index = 0;
    for (const auto& rule : rules.descriptions()) {
        const auto bit = std::uint64_t{1} << index++;
        const auto name = rule.ecotope + "/" + std::to_string(rule.index) + " " + rule.pool;
        groups[{Kind::Rule, name}] = bit;
        groups[{Kind::Pass, passes.at(static_cast<std::size_t>(rule.pass))}] |= bit;
        groups[{Kind::Ecotope, rule.ecotope}] |= bit;
        for (const auto& field : rule.fields)
            groups[{Kind::Field, field}] |= bit;
    }
    std::vector<PreviewLayer> layers;
    for (const auto& [key, mask] : groups) {
        const bool hidden = std::any_of(old.begin(), old.end(), [&](const auto& layer) {
            return !layer.enabled && layer.kind == key.first && layer.name == key.second;
        });
        layers.push_back({key.first, key.second, mask, !hidden});
    }
    return layers;
}
} // namespace

EcotopePreview::EcotopePreview(EcotopePreviewInput source,
                               EcotopeWindow bounds,
                               std::uint64_t initialSeed)
    : input(std::move(source))
    , window(bounds)
    , currentSeed(initialSeed) {
    Require(!input.files.empty() && input.files.size() <= 64, "expected 1 to 64 ecotope files");
    reload();
}

EcotopePreview::EcotopePreview(EcotopePreviewInput source,
                               EcotopeWindow bounds,
                               std::uint64_t initialSeed,
                               EcotopeRules compiled,
                               std::vector<PreviewLayer> initialLayers,
                               std::vector<PreviewSite> initialFootprint,
                               std::vector<std::string> initialBytes)
    : input(std::move(source))
    , window(bounds)
    , currentSeed(initialSeed)
    , bytes(std::move(initialBytes))
    , rules(std::move(compiled))
    , filters(std::move(initialLayers))
    , footprint(std::move(initialFootprint)) {}

EcotopePreview EcotopePreview::FromGraphs(std::span<const EcotopeGraph> graphs,
                                          EcotopePreviewInput source,
                                          EcotopeWindow bounds,
                                          std::uint64_t initialSeed) {
    auto irFiles = LowerGraphs(graphs);
    auto compiled = EcotopeRules::Compile(irFiles, source.biomes, source.pools, source.classify);
    auto layers = Layers(compiled, {});
    auto footprint = Evaluate(compiled, bounds, source.sample, initialSeed);
    return EcotopePreview(std::move(source),
                          bounds,
                          initialSeed,
                          std::move(compiled),
                          std::move(layers),
                          std::move(footprint),
                          std::move(irFiles));
}

EcotopePreview EcotopePreview::Open(const std::filesystem::path& scene,
                                    EcotopeWindow bounds,
                                    std::uint64_t initialSeed) {
    const auto config = Parse(Read(scene));
    FieldsOptional(
        config, {"biomes", "pools", "kit_id", "parts", "rules", "sample"}, {"part_bounds"});
    const auto path = [&](const Json& value) {
        return scene.parent_path() / Filesystem::PathFromUtf8(value.get<std::string>());
    };
    EcotopePreviewInput source;
    source.biomes = BiomeTable::Load(path(config.at("biomes")));
    Require(source.biomes.ok(), "invalid preview biome table");
    const auto& parts = config.at("parts");
    Require(parts.is_object(), "expected preview part inventory");
    std::map<std::string, ModTier> tiers;
    for (const auto& [part, tier] : parts.items()) {
        Require(tier == "sim_data" || tier == "client_cosmetic", "invalid part tier");
        tiers.emplace(part, tier == "sim_data" ? ModTier::SimData : ModTier::ClientCosmetic);
    }
    source.pools =
        Authoring::LoadVariationSets(Read(path(config.at("pools"))),
                                     Id(config, "kit_id"),
                                     [&](const std::string& part) { return tiers.contains(part); });
    source.classify = [inventory = std::move(tiers)](const std::string& part) {
        return inventory.at(part);
    };
    if (config.contains("part_bounds")) {
        const auto& boundsMap = config.at("part_bounds");
        Require(boundsMap.is_object(), "expected preview part_bounds object");
        std::map<std::string, EcotopePartBounds> measured;
        for (const auto& [part, entry] : boundsMap.items()) {
            Require(entry.is_object(), "invalid preview part_bounds entry");
            if (entry.contains("footprint")) {
                Fields(entry, {"height_m", "footprint", "contact_centroid"});
                const double h = Number(entry.at("height_m"), 0.0, 1000.0, "height_m");
                const auto& fp = entry.at("footprint");
                Require(fp.is_array() && fp.size() >= 3 &&
                            fp.size() <= EcotopePartBounds::maxFootprintVertices,
                        "invalid preview footprint");
                std::vector<std::array<double, 2>> poly;
                poly.reserve(fp.size());
                for (const auto& vertex : fp) {
                    Require(vertex.is_array() && vertex.size() == 2,
                            "invalid preview footprint vertex");
                    poly.push_back({Number(vertex[0], -1000.0, 1000.0, "footprint"),
                                    Number(vertex[1], -1000.0, 1000.0, "footprint")});
                }
                const auto& centroid = entry.at("contact_centroid");
                Require(centroid.is_array() && centroid.size() == 2,
                        "invalid preview contact_centroid");
                measured.emplace(
                    part,
                    EcotopePartBounds::FromPropFootprint(
                        poly,
                        {Number(centroid[0], -1000.0, 1000.0, "contact_centroid"),
                         Number(centroid[1], -1000.0, 1000.0, "contact_centroid")},
                        h));
            } else {
                FieldsOptional(entry, {"height_m"}, {"footprint_radius_m"});
                const double h = Number(entry.at("height_m"), 0.0, 1000.0, "height_m");
                const double r = entry.contains("footprint_radius_m")
                                     ? Number(entry.at("footprint_radius_m"),
                                              0.0,
                                              1000.0,
                                              "footprint_radius_m")
                                     : 0.0;
                measured.emplace(part, EcotopePartBounds{h, r});
            }
        }
        source.measure = [measured = std::move(measured)](const std::string& part) {
            const auto found = measured.find(part);
            if (found != measured.end()) {
                return found->second;
            }
            return EcotopePartBounds{std::numeric_limits<double>::infinity(), 0.0};
        };
    }
    const auto& local = config.at("sample");
    Fields(local, {"biome", "culture", "weights"});
    EcotopeSample sample;
    const auto biome = Id(local, "biome");
    for (const auto& definition : source.biomes.biomes()) {
        if (definition.name == biome)
            sample.biome = definition.id;
    }
    Require(sample.biome != kNoBiome, "unknown preview biome");
    sample.culture = local.at("culture").get<std::string>();
    const auto& weights = local.at("weights");
    Require(weights.is_array() && weights.size() == sample.weights.size(),
            "expected eight weights");
    for (std::size_t i = 0; i < sample.weights.size(); ++i) {
        const auto& weight = weights.at(i);
        Require(weight.is_number_unsigned() && weight <= 255, "invalid channel weight");
        sample.weights.at(i) = weight.get<std::uint8_t>();
    }
    source.sample = [sample](int, int) {
        return sample;
    };
    Require(config.at("rules").is_array(), "expected rule paths");
    for (const auto& file : config.at("rules"))
        source.files.push_back(path(file));
    return EcotopePreview(std::move(source), bounds, initialSeed);
}

bool EcotopePreview::reload() {
    if (input.files.empty()) {
        return false;
    }
    std::vector<std::string> next;
    for (const auto& file : input.files) {
        auto& contents = next.emplace_back(Read(file));
        Require(contents.size() <= EcotopeGraph::maxGraphBytes, "ecotope file exceeds 256 KiB");
        if (!IsEcotopeGraphJson(contents)) {
            Require(contents.size() <= 65536, "ecotope file exceeds 64 KiB");
        }
    }
    if (bytes == next)
        return false;
    std::vector<std::string> irFiles;
    irFiles.reserve(next.size());
    for (const auto& contents : next) {
        if (IsEcotopeGraphJson(contents)) {
            irFiles.push_back(EcotopeGraph::FromJson(contents).compileToIr());
        } else {
            irFiles.push_back(contents);
        }
    }
    auto compiled =
        EcotopeRules::Compile(irFiles, input.biomes, input.pools, input.classify, input.measure);
    if (!bytes.empty() && SameCanonicalFiles(rules.canonicalFiles(), compiled.canonicalFiles())) {
        bytes = std::move(next);
        return false;
    }
    auto layers = Layers(compiled, filters);
    footprint = Evaluate(compiled, window, input.sample, currentSeed);
    rules = std::move(compiled);
    filters = std::move(layers);
    bytes = std::move(next);
    return true;
}

bool EcotopePreview::applyGraphs(std::span<const EcotopeGraph> graphs) {
    auto irFiles = LowerGraphs(graphs);
    auto compiled = EcotopeRules::Compile(irFiles, input.biomes, input.pools, input.classify);
    if (SameCanonicalFiles(rules.canonicalFiles(), compiled.canonicalFiles())) {
        return false;
    }
    auto layers = Layers(compiled, filters);
    footprint = Evaluate(compiled, window, input.sample, currentSeed);
    rules = std::move(compiled);
    filters = std::move(layers);
    bytes = std::move(irFiles);
    return true;
}

void EcotopePreview::scrub(std::uint64_t value) {
    if (currentSeed != value) {
        footprint = Evaluate(rules, window, input.sample, value);
        currentSeed = value;
    }
}

void EcotopePreview::setRegion(EcotopeWindow bounds) {
    footprint = Evaluate(rules, bounds, input.sample, currentSeed);
    window = bounds;
}

void EcotopePreview::enable(std::size_t layer, bool enabled) {
    filters.at(layer).enabled = enabled;
}

void EcotopePreview::isolate(std::size_t layer) {
    const auto mask = filters.at(layer).rules;
    for (auto& filter : filters)
        filter.enabled = filter.kind != Kind::Rule || (filter.rules & mask) != 0;
}

void EcotopePreview::showAll() {
    for (auto& filter : filters)
        filter.enabled = true;
}

std::uint64_t EcotopePreview::visibleRules() const {
    std::uint64_t mask = 0;
    for (const auto& filter : filters) {
        if (filter.kind == Kind::Rule)
            mask |= filter.rules;
    }
    for (const auto& filter : filters) {
        if (!filter.enabled)
            mask &= ~filter.rules;
    }
    return mask;
}

std::vector<PreviewMarker> EcotopePreview::project(PreviewCamera camera, double aspect) const {
    Require(std::isfinite(aspect) && aspect > 0, "invalid preview aspect ratio");
    const double width = window.width * cell;
    const double height = window.height * cell;
    const double fit = 0.96 / std::max(width / aspect, height);
    Require(camera.x >= 0 && camera.x <= 1 && camera.z >= 0 && camera.z <= 1 &&
                camera.yawDegrees >= -180 && camera.yawDegrees <= 180,
            "invalid walk pose");
    constexpr float radians = DeterministicMath::kPi / 180.0f;
    constexpr float halfFov = PreviewCamera::verticalFov * radians / 2;
    const double focal = 0.5 * DeterministicMath::Cos(halfFov) / DeterministicMath::Sin(halfFov);
    const float angle = camera.yawDegrees * radians;
    const float dxForward = DeterministicMath::Sin(angle);
    const float dzForward = DeterministicMath::Cos(angle);
    const float length = DeterministicMath::Sqrt(dxForward * dxForward + dzForward * dzForward);
    const double sine = dxForward / length;
    const double cosine = dzForward / length;
    const auto mask = visibleRules();
    std::vector<PreviewMarker> markers;
    for (std::size_t i = 0; i < footprint.size(); ++i) {
        const auto& site = footprint.at(i);
        if ((mask & (std::uint64_t{1} << site.rule)) == 0)
            continue;
        const double x = site.placement.x - window.cellX * cell;
        const double z = site.placement.z - window.cellZ * cell;
        if (!camera.walk) {
            markers.push_back(
                {i, 0.5 + (x - width / 2) * fit / aspect, 0.5 + (z - height / 2) * fit, fit, 0});
            continue;
        }
        const double dx = x - width * camera.x;
        const double dz = z - height * camera.z;
        const double depth = dx * sine - dz * cosine;
        if (depth <= 0.1)
            continue;
        const double scale = focal / depth;
        const double u = 0.5 + (dx * cosine + dz * sine) * scale / aspect;
        const double v = 0.5 + 1.65 * scale;
        if (u >= 0 && u <= 1 && v <= 1)
            markers.push_back({i, u, v, scale, depth});
    }
    if (camera.walk)
        std::stable_sort(markers.begin(), markers.end(), [](const auto& a, const auto& b) {
            return a.depth > b.depth;
        });
    return markers;
}

} // namespace Luminumbra::World
