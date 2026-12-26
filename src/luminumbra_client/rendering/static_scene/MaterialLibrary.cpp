#include "MaterialLibrary.h"

#include "AuthoredGrain.h"
#include "KitFinishTable.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;
using Bytes = std::vector<std::uint8_t>;
using Path = std::filesystem::path;
using Authoring::Detail::Sha256;

void Require(bool ok, const char* rule) {
    if (!ok)
        throw std::invalid_argument(rule);
}

Bytes Read(const Path& path, std::size_t limit, const char* rule) {
    Require(std::filesystem::is_regular_file(std::filesystem::symlink_status(path)), rule);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    Require(length > 0 && static_cast<std::uint64_t>(length) <= limit, rule);
    Bytes bytes(static_cast<std::size_t>(length));
    file.seekg(0);
    Require(static_cast<bool>(file.read(reinterpret_cast<char*>(bytes.data()), length)), rule);
    return bytes;
}

std::string_view Text(const Bytes& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

Json Document(const Bytes& bytes) {
    const auto text = Text(bytes);
    Require(Persistence::SavedInputLimits::JsonDepthAllowed(text) &&
                text.find('\0') == std::string_view::npos,
            "matlib.fields");
    std::vector<std::set<std::string>> keys;
    return Json::parse(text, [&](int, Json::parse_event_t event, Json& item) {
        if (event == Json::parse_event_t::object_start)
            keys.emplace_back();
        else if (event == Json::parse_event_t::key)
            Require(keys.back().insert(item.get<std::string>()).second, "matlib.fields");
        else if (event == Json::parse_event_t::object_end)
            keys.pop_back();
        return true;
    });
}

void Fields(const Json& row,
            std::initializer_list<const char*> required,
            std::initializer_list<const char*> optional = {},
            const char* rule = "matlib.fields") {
    auto size = required.size();
    for (const auto* field : optional)
        if (row.contains(field))
            ++size;
    Require(row.is_object() && row.size() == size, rule);
    for (const auto* field : required)
        Require(row.contains(field), rule);
}

bool Version(std::string_view value) {
    for (int i = 0; i < 3; ++i) {
        const auto end = value.find('.');
        const auto part = value.substr(0, end);
        if (part.empty() || (part.size() > 1 && part.front() == '0') ||
            part.find_first_not_of("0123456789") != std::string_view::npos ||
            (end == std::string_view::npos) != (i == 2))
            return false;
        if (i != 2)
            value.remove_prefix(end + 1);
    }
    return true;
}

struct Band {
    std::string id;
    std::size_t first, rows;
};

std::vector<Band> Bands(const Json& row, std::size_t edge) {
    if (!row.contains("strips"))
        return {{"", 0, edge}};
    const auto& strips = row.at("strips");
    Require(strips.is_array() && !strips.empty() && strips.size() <= 32, "matlib.strip");
    std::vector<Band> result;
    std::set<std::string> ids;
    std::size_t first = 0;
    for (const auto& strip : strips) {
        Fields(strip, {"id", "first_row", "rows"}, {}, "matlib.strip");
        const auto id = strip.at("id").get<std::string>();
        const auto& count = strip.at("rows");
        Require(Materials::IsPhysicalMaterialId(id) && ids.insert(id).second &&
                    strip.at("first_row").is_number_unsigned() && strip.at("first_row") == first &&
                    count.is_number_unsigned() && count >= 2 && count <= edge - first,
                "matlib.strip");
        const auto rows = count.get<std::size_t>();
        result.push_back({id, first, rows});
        first += rows;
    }
    Require(first == edge, "matlib.strip");
    return result;
}

using Histogram = std::array<std::size_t, 256>;
double Rank(const Histogram& counts, std::size_t rank) {
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (rank <= counts[i])
            return static_cast<double>(i) / 255;
        rank -= counts[i];
    }
    throw std::invalid_argument("matlib.extent");
}

const auto linear = [] {
    std::array<double, 256> table{};
    for (std::size_t i = 0; i < table.size(); ++i) {
        const double v = static_cast<double>(i) / 255;
        table[i] = v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
    }
    return table;
}();

struct Maps {
    Bytes base, normal, orm, height;
    void Append(StaticTextureArray& array,
                const Band& band,
                const Json& limits,
                const Materials::PhysicalMaterial& physical,
                std::size_t entry) const {
        const std::size_t first = band.first * array.edge, count = band.rows * array.edge;
        const std::size_t stride = 4ull * array.edge * array.edge;
        const auto base_offset = entry * stride;
        const auto data_offset = 2 * base_offset;
        const double threshold = limits.value("luminance_when_metallic_above", -1.);
        const double low = limits.at("luminance_min"), high = limits.value("luminance_max", 1.);
        Histogram greens{}, blues{};
        double total = 0;
        for (std::size_t i = first; i < first + count; ++i) {
            const auto src = 3 * i, dst = 4 * i;
            Require(normal[src + 2] >= 128, "matlib.normal");
            ++greens[orm[src + 1]];
            ++blues[orm[src + 2]];
            const double y = .2126 * linear[base[src]] + .7152 * linear[base[src + 1]] +
                             .0722 * linear[base[src + 2]];
            total += y;
            if (orm[src + 2] / 255. > threshold)
                Require(y >= low - 1e-12 && y <= high + 1e-12, "matlib.luminance");
            // Luminance checks need linear light. Keep the original codes for the GPU.
            for (std::size_t c = 0; c < 3; ++c) {
                array.base_srgb8_alpha8[base_offset + dst + c] = base[src + c];
                array.data_rgba8[data_offset + dst + c] = normal[src + c];
                array.data_rgba8[data_offset + stride + dst + c] = orm[src + c];
            }
            if (!height.empty())
                array.data_rgba8[data_offset + dst + 3] = height[i];
        }
        const double median = (Rank(greens, (count + 1) / 2) + Rank(greens, count / 2 + 1)) * .5;
        Require(median >= limits.at("roughness_median_min") &&
                    Rank(greens, (5 * count + 99) / 100) >= limits.at("roughness_p5_min"),
                "matlib.roughness");
        Require(Rank(blues, (99 * count + 99) / 100) <=
                    limits.value("metallic_texture_p99_max", 1.),
                "matlib.metallic");
        const double mean = total / static_cast<double>(count);
        Require(mean >= physical.albedoMin - 1e-7 && mean <= physical.albedoMax + 1e-7,
                "matlib.albedo");
    }
};

Json ReadManifest(const Path& directory, const std::string& manifest_sha256) {
    const auto raw = Read(directory / "matlib.json", 1 << 20, "matlib.pin");
    Require(Sha256(raw) == manifest_sha256, "matlib.pin");
    auto doc = Document(raw);
    Fields(doc, {"schema", "version", "edge", "materials"});
    Require(doc.at("schema") == "luminumbra.matlib.v1" && doc.at("version").is_string() &&
                Version(doc.at("version").get_ref<const std::string&>()),
            "matlib.version");
    const auto& size = doc.at("edge");
    Require(size.is_number_unsigned() && size >= 4 && size <= 2048, "matlib.extent");
    const auto edge = size.get<std::uint32_t>();
    const std::size_t pixels = edge * edge;
    const auto& rows = doc.at("materials");
    Require(std::has_single_bit(edge) && rows.is_array() && !rows.empty() && rows.size() <= 63 &&
                rows.size() * pixels <= (1u << 24),
            "matlib.extent");
    return doc;
}
} // namespace

std::uint64_t MaterialLibrary::TextureBytes(const Path& directory,
                                            const std::string& manifest_sha256) {
    const auto doc = ReadManifest(directory, manifest_sha256);
    const auto edge = doc.at("edge").get<std::uint64_t>();
    // One base colour layer and two data layers per entry in StaticTextureArray.
    return 12 * edge * edge * doc.at("materials").size();
}

MaterialLibrary MaterialLibrary::Load(const Path& directory,
                                      const std::string& manifest_sha256,
                                      const Path& physical_registry) {
    const auto doc = ReadManifest(directory, manifest_sha256);
    const auto edge = doc.at("edge").get<std::uint32_t>();
    const std::size_t pixels = edge * edge;
    const auto& rows = doc.at("materials");
    const auto registry = Materials::PhysicalMaterialRegistry::Parse(
        Text(Read(physical_registry, Materials::kMaxPhysicalMaterialBytes, "matlib.physical")));
    const auto classes = Json::parse(Kit::kFinishTable).at("classes");
    auto array = std::make_shared<StaticTextureArray>();
    array->identity = manifest_sha256;
    array->edge = edge;
    array->entries = static_cast<std::uint32_t>(rows.size());
    array->base_srgb8_alpha8.resize(4 * pixels * array->entries, 255);
    array->data_rgba8.resize(8 * pixels * array->entries, 255);
    MaterialLibrary library;
    library.pin_ = manifest_sha256;
    std::set<std::string> files{"matlib.json"};
    std::string previous;
    std::uint32_t entry = 0;
    for (const auto& row : rows) {
        Fields(row,
               {"id",
                "family",
                "finish_class",
                "physical_material_id",
                "texels_per_m",
                "repeat_m",
                "maps"},
               {"strips", "macro_amplitude", "grain"});
        Require(!row.contains("grain") || Authoring::GrainIndex(row.at("grain")), "matlib.grain");
        Require(!row.contains("macro_amplitude") || row.at("macro_amplitude").is_number(),
                "matlib.macro_amplitude");
        const auto amplitude = row.value("macro_amplitude", 0.0);
        Require(amplitude >= 0 && amplitude <= 0.5, "matlib.macro_amplitude");
        const auto id = row.at("id").get<std::string>();
        Require(Materials::IsPhysicalMaterialId(id) && previous < id, "matlib.id");
        previous = id;
        Require(Materials::IsPhysicalMaterialId(row.at("family").get<std::string>()),
                "matlib.family");
        const auto finish = row.at("finish_class").get<std::string>();
        Require(classes.contains(finish) && classes.at(finish).contains("roughness_p5_min"),
                "matlib.finish");
        const auto& limits = classes.at(finish);
        const auto* physical = registry.Find(row.at("physical_material_id").get<std::string>());
        Require(physical && !physical->transparent, "matlib.physical");
        const auto& density = row.at("texels_per_m");
        const auto& repeat = row.at("repeat_m");
        Require(density.is_number() && repeat.is_number() && density > 0 && repeat > 0 &&
                    std::abs(density.get<double>() * repeat.get<double>() - edge) <= .01 * edge,
                "matlib.density");
        const auto& hashes = row.at("maps");
        Fields(hashes, {"base_color", "normal", "orm"}, {"height"}, "matlib.map");
        const auto map = [&](const std::string& role) {
            const bool height = role == "height";
            const auto member = id + "." + role + (height ? ".r8" : ".rgb8");
            const auto length = pixels * (height ? 1u : 3u);
            auto data = Read(directory / member, length, "matlib.map");
            Require(data.size() == length && hashes.at(role) == Sha256(data), "matlib.map");
            files.insert(member);
            return data;
        };
        const Maps maps{map("base_color"),
                        map("normal"),
                        map("orm"),
                        hashes.contains("height") ? map("height") : Bytes{}};
        for (const auto& band : Bands(row, edge)) {
            maps.Append(*array, band, limits, *physical, entry);
            auto material = std::make_shared<StaticMaterial>();
            material->identity = manifest_sha256 + "/" + id + "/" + band.id;
            material->metallic = limits.at("metallic_max").get<double>();
            material->library = array;
            material->library_entry = entry;
            material->wear.enabled = amplitude > 0;
            material->wear.macro_amplitude = amplitude;
            material->grain = AuthoredGrain(row);
            if (!band.id.empty()) {
                material->strip_v = {(static_cast<float>(band.first) + .5f) /
                                         static_cast<float>(edge),
                                     static_cast<float>(band.rows - 1) / static_cast<float>(edge)};
            }
            library.surfaces_.emplace(std::pair{id, band.id},
                                      Surface{finish, physical->id, material});
        }
        ++entry;
    }
    for (const auto& member : std::filesystem::directory_iterator(directory))
        Require(files.erase(member.path().filename().string()) == 1, "matlib.inventory");
    Require(files.empty(), "matlib.inventory");
    return library;
}

const MaterialLibrary::Surface& MaterialLibrary::Resolve(const std::string& id,
                                                         const std::string& strip) const {
    const auto it = surfaces_.lower_bound({id, ""});
    if (it == surfaces_.end() || it->first.first != id)
        throw std::invalid_argument("matlib.id: unknown entry " + id);
    const auto match = surfaces_.find({id, strip});
    if (match == surfaces_.end())
        throw std::invalid_argument("matlib.strip: invalid strip '" + strip + "' for " + id);
    return match->second;
}

std::vector<StaticDraw> MaterialLibrary::LoadPart(const Path& mesh,
                                                  const std::string& instance,
                                                  const std::string& bindings_sha256) const {
    auto path = mesh;
    path += ".matlib.json";
    const auto raw = Read(path, 1 << 20, "matlib.bindings");
    const auto doc = Document(raw);
    if (doc.contains("schema") && doc.at("schema") == "luminumbra.matlib.draws.v1") {
        // The original source contract already required sRGB base colour.
        Fields(doc, {"schema", "sha256", "mesh_sha256", "ranges"});
    } else {
        Fields(doc, {"schema", "sha256", "mesh_sha256", "base_color_space", "ranges"});
        Require(doc.at("schema") == "luminumbra.matlib.draws.v2" &&
                    doc.at("base_color_space") == "srgb",
                "matlib.bindings");
    }
    Require(doc.at("sha256") == pin_, "matlib.pin");
    const auto& ranges = doc.at("ranges");
    Require(ranges.is_array() && !ranges.empty() && ranges.size() <= 65536, "matlib.ranges");
    const auto bytes = Read(mesh, 256u << 20, "matlib.mesh");
    constexpr std::size_t header = 28;
    static_assert(sizeof(StaticVertex) == 32);
    const bool growth = Text(bytes).starts_with("LMS6");
    const bool wind = growth || Text(bytes).starts_with("LMS5");
    Require(doc.at("mesh_sha256") == Sha256(bytes) && bytes.size() >= header &&
                (wind || Text(bytes).starts_with("LMSH")),
            "matlib.mesh");
    const auto identity = Sha256(raw);
    Require(bindings_sha256.empty() || identity == bindings_sha256,
            "matlib.bindings digest mismatch");
    const auto word = [&](std::size_t offset) {
        std::uint32_t result{};
        std::memcpy(&result, bytes.data() + offset, sizeof(result));
        return result;
    };
    const auto vertices = word(4), indices = word(8);
    Require(vertices > 0 && vertices <= 4000000 && indices <= 12000000, "matlib.mesh");
    const auto start = header + sizeof(StaticVertex) * vertices;
    const auto windStart = start + sizeof(std::uint32_t) * indices;
    const auto windEnd = windStart + (wind ? sizeof(Authoring::WindWeights) * vertices : 0);
    if (growth) {
        Require(Authoring::ValidGrowthMesh(std::as_bytes(std::span(bytes)), vertices, indices),
                "matlib.growth");
    } else {
        Require(bytes.size() == windEnd, "matlib.mesh");
    }

    // Compact each draw independently. A vertex shared by two ranges must
    // remain reachable in either draw without copying the entire mesh.
    std::vector<std::pair<std::size_t, std::uint32_t>> remap(vertices);
    std::vector<StaticDraw> draws;
    std::size_t cursor = 0;
    for (const auto& range : ranges) {
        Fields(range, {"id", "strip", "count"});
        const auto& count = range.at("count");
        Require(count.is_number_unsigned() && count > 0 && count <= indices - cursor &&
                    count.get<std::size_t>() % 3 == 0,
                "matlib.ranges");
        const auto id = range.at("id").get<std::string>();
        const auto strip = range.at("strip").get<std::string>();
        const auto& surface = Resolve(id, strip);
        auto submesh = std::make_shared<StaticMesh>();
        submesh->identity = identity + "/" + std::to_string(draws.size());
        const auto end = cursor + count.get<std::size_t>();
        for (; cursor < end; ++cursor) {
            const auto index = word(start + 4 * cursor);
            Require(index < vertices, "matlib.index");
            auto& [generation, local] = remap[index];
            if (generation != draws.size() + 1) {
                generation = draws.size() + 1;
                local = static_cast<std::uint32_t>(submesh->vertices.size());
                auto& vertex = submesh->vertices.emplace_back();
                std::memcpy(
                    &vertex, bytes.data() + header + sizeof(vertex) * index, sizeof(vertex));
                if (wind) {
                    std::memcpy(submesh->wind.emplace_back().data(),
                                bytes.data() + windStart + sizeof(Authoring::WindWeights) * index,
                                sizeof(Authoring::WindWeights));
                }
                if (growth) {
                    submesh->growth_order.push_back(
                        std::bit_cast<float>(word(windEnd + sizeof(float) * index)));
                }
                Require(strip.empty() || (vertex.uv[1] >= 0 && vertex.uv[1] <= 1), "matlib.uv");
                auto& box = submesh->bounds;
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    const double value = vertex.position[axis];
                    box.minimum[axis] = local == 0 ? value : std::min(box.minimum[axis], value);
                    box.maximum[axis] = local == 0 ? value : std::max(box.maximum[axis], value);
                }
            }
            submesh->indices.push_back(local);
        }
        StaticDraw draw;
        draw.key = {instance, "part", static_cast<std::uint32_t>(draws.size())};
        draw.material_id = id;
        draw.material = surface.material;
        draw.mesh = submesh;
        draw.world_bounds = submesh->bounds;
        draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        draws.push_back(std::move(draw));
    }
    Require(cursor == indices, "matlib.ranges");
    return draws;
}
} // namespace Luminumbra::Rendering
