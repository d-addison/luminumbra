#include "KitFinish.h"
#include "../KitGlassImport.h"
#include "KitFinishTable.h"
#include "KitTextures.h"
#include "luminumbra_common/authoring/MaterialGrain.h"

#include <cgltf.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Kit {
namespace {
using Json = nlohmann::json;

void Check(bool condition, std::string_view rule) {
    if (!condition)
        throw std::runtime_error(std::string(rule));
}

bool Unit(const Json& v) {
    return v.is_number() && v >= 0 && v <= 1;
}

void CheckExtensions(const Json& value,
                     const Json& allowed,
                     const Json& doc,
                     const Json* parent = nullptr) {
    if (value.is_object() && value.contains("extensions")) {
        const auto& extensions = value.at("extensions");
        Check(extensions.is_object(), "extension.unsupported");
        const auto listed = [&doc](const char* field, const std::string& target) {
            return doc.contains(field) && doc.at(field).is_array() &&
                   std::find(doc.at(field).begin(), doc.at(field).end(), target) !=
                       doc.at(field).end();
        };
        for (const auto& [name, payload] : extensions.items()) {
            if (name == "KHR_texture_basisu" || name == kTextureBc) {
                if (name == kTextureBc) {
                    Check(listed("extensionsUsed", name),
                          "KTX2: missing direct BC in extensionsUsed");
                    Check(value.contains("source") || extensions.contains("KHR_texture_basisu"),
                          "KTX2: direct BC needs a PNG or Basis fallback");
                    if (value.contains("source"))
                        Check(value.at("source").is_number_unsigned() && doc.contains("images") &&
                                  value.at("source") < doc.at("images").size(),
                              "KTX2: invalid PNG fallback source");
                } else {
                    Check(listed("extensionsUsed", name) &&
                              (value.contains("source") || listed("extensionsRequired", name)),
                          "KTX2: missing KHR_texture_basisu declaration");
                }
                Check(doc.contains("textures") && parent == &doc.at("textures") &&
                          payload.contains("source") && payload.at("source").is_number_unsigned() &&
                          doc.contains("images") && payload.at("source") < doc.at("images").size(),
                      "extension.unsupported: KTX2 texture source");
                continue;
            }
            Check(payload.is_object() &&
                      std::find(allowed.begin(), allowed.end(), name) != allowed.end() &&
                      doc.contains("materials") && parent == &doc.at("materials"),
                  "extension.unsupported: " + name);
        }
    }
    if (value.is_structured())
        for (const auto& child : value)
            CheckExtensions(child, allowed, doc, &value);
}

// Resolve the common overlay once, before the class-specific allowlist.
void CompileEmission(const Json& material,
                     const Json& extras,
                     size_t textureCount,
                     const Json& layer,
                     Json& extensions,
                     Json& record) {
    bool emissive = false;
    if (material.contains("emissiveFactor")) {
        const auto& f = material.at("emissiveFactor");
        Check(f.is_array() && f.size() == 3 && std::all_of(f.begin(), f.end(), Unit),
              "material.emissive_factor");
        record["emissiveFactor"] = f;
        emissive = std::any_of(f.begin(), f.end(), [](const Json& v) { return v > 0; });
    }
    if (material.contains("emissiveTexture")) {
        const auto& texture = material.at("emissiveTexture");
        Check(texture.contains("index") && texture.at("index").is_number_unsigned() &&
                  texture.at("index") < textureCount,
              "material.emissive_texture");
        record["emissiveTexture"] = texture;
        emissive = true;
    }
    for (const auto& key : extras.items())
        Check(!key.key().starts_with("luminumbra_") || key.key() == "luminumbra_emission" ||
                  key.key() == "luminumbra_material_class" || key.key() == Authoring::kGrainKey,
              "material.extras_unknown");
    Check(!extras.contains(Authoring::kGrainKey) ||
              Authoring::GrainIndex(extras.at(Authoring::kGrainKey)),
          "material.grain");
    const auto key = layer.at("extension").get<std::string>();
    const auto& range = layer.at("strength");
    const bool hasExtension = extensions.contains(key);
    Json strength;
    if (hasExtension) {
        const auto& payload = extensions.at(key);
        Check(
            !extras.contains("luminumbra_emission") && payload.is_object() &&
                (payload.empty() || (payload.size() == 1 && payload.contains("emissiveStrength"))),
            "material.emissive_strength");
        strength = payload.value("emissiveStrength", range.at(2));
        extensions.erase(key);
    } else if (extras.contains("luminumbra_emission")) {
        const auto& sidecar = extras.at("luminumbra_emission");
        Check(sidecar.size() == 1 && sidecar.contains("intensity"), "material.emission_sidecar");
        strength = sidecar.at("intensity");
    } else {
        return;
    }
    Check(strength.is_number() && strength >= range.at(0) && strength <= range.at(1),
          hasExtension ? "material.emissive_strength" : "material.emission_sidecar");
    Check(emissive || strength == 0, "material.emission_without_emissive");
    record["emissiveStrength"] = strength;
}

struct Map {
    std::vector<stbi_uc> decoded;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> png{nullptr, stbi_image_free};
    const stbi_uc* pixels = nullptr;
    int width = 1, height = 1, coord = 0;
    cgltf_wrap_mode s = cgltf_wrap_mode_repeat, t = cgltf_wrap_mode_repeat;

    Map(const cgltf_data& data, const Json& pbr, const char* slot, const cgltf_texture_view& view) {
        if (!pbr.contains(slot))
            return;
        const auto& info = pbr.at(slot);
        Check(info.contains("index") && info.at("index").is_number_unsigned() &&
                  (!info.contains("texCoord") ||
                   (info.at("texCoord").is_number_unsigned() &&
                    info.at("texCoord") <= std::numeric_limits<int>::max())) &&
                  view.texture && (view.texture->has_basisu || view.texture->image),
              "material.texture");
        coord = view.texcoord;
        if (const auto* sampler = view.texture->sampler) {
            s = sampler->wrap_s;
            t = sampler->wrap_t;
        }
        if (const auto bytes = EmbeddedKtx(data, *view.texture); !bytes.empty()) {
            const auto kind =
                std::string_view(slot) == "baseColorTexture" ? MapKind::Color : MapKind::Orm;
            auto texture = Transcode(bytes, kind);
            auto& first = texture.mips.front();
            width = static_cast<int>(first.width);
            height = static_cast<int>(first.height);
            decoded = std::move(first.rgba8);
            pixels = decoded.data();
            return;
        }
        const auto& image = *view.texture->image;
        const auto* buffer = image.buffer_view;
        Check(!image.uri && image.mime_type && std::string_view(image.mime_type) == "image/png" &&
                  buffer && buffer->size >= 33 && buffer->size <= std::numeric_limits<int>::max(),
              "material.texture: expected embedded PNG");
        const auto* bytes = cgltf_buffer_view_data(buffer);
        const int n = static_cast<int>(buffer->size);
        Check(bytes && std::memcmp(bytes, "\x89PNG\r\n\x1a\n", 8) == 0 && bytes[24] == 8 &&
                  (bytes[25] == 2 || bytes[25] == 6) && bytes[28] == 0 &&
                  stbi_info_from_memory(bytes, n, &width, &height, nullptr) &&
                  static_cast<int64_t>(width) * height <= 16777216,
              "material.texture: expected non-interlaced 8-bit RGB(A) PNG up to 16M pixels");
        png.reset(stbi_load_from_memory(bytes, n, &width, &height, nullptr, 4));
        pixels = png.get();
        Check(pixels != nullptr, "material.texture: cannot decode PNG");
    }

    static int Wrap(int i, int size, cgltf_wrap_mode mode) {
        if (mode == cgltf_wrap_mode_clamp_to_edge)
            return std::clamp(i, 0, size - 1);
        Check(mode == cgltf_wrap_mode_repeat || mode == cgltf_wrap_mode_mirrored_repeat,
              "material.texture: invalid wrap mode");
        const int period = mode == cgltf_wrap_mode_repeat ? size : 2 * size;
        i = (i % period + period) % period;
        return i < size ? i : period - 1 - i;
    }

    size_t Offset(int x, int y) const {
        return static_cast<size_t>(Wrap(y, height, t) * width + Wrap(x, width, s));
    }

    const cgltf_accessor* Uvs(const cgltf_primitive& primitive) const {
        if (!pixels)
            return nullptr;
        const auto* uv = cgltf_find_accessor(&primitive, cgltf_attribute_type_texcoord, coord);
        Check(uv && !uv->is_sparse && uv->buffer_view && uv->type == cgltf_type_vec2 &&
                  uv->component_type == cgltf_component_type_r_32f,
              "attribute.texcoord: expected TEXCOORD_" + std::to_string(coord));
        return uv;
    }

    std::pair<double, double> Read(const cgltf_accessor* uv, size_t index) const {
        float v[2]{};
        if (uv)
            Check(index < uv->count && cgltf_accessor_read_float(uv, index, v, 2),
                  "attribute.texcoord");
        return {static_cast<double>(v[0]) * width, static_cast<double>(v[1]) * height};
    }
};

// Clip in one UV domain while interpolating the other. Metallic and base colour
// can use different resolutions, samplers and even different texture coordinates.
using Point = std::array<double, 4>;
using Polygon = std::vector<Point>;

Polygon Clip(const Polygon& polygon, size_t axis, double bound, bool lower) {
    Polygon clipped;
    Point prev = polygon.back();
    for (const auto& p : polygon) {
        const auto inside = [&](const Point& v) {
            return lower ? v[axis] >= bound : v[axis] <= bound;
        };
        if (inside(prev) != inside(p)) {
            const double t = (bound - prev[axis]) / (p[axis] - prev[axis]);
            Point intersection{};
            for (size_t i = 0; i < p.size(); ++i)
                intersection[i] = prev[i] + t * (p[i] - prev[i]);
            clipped.push_back(intersection);
        }
        if (inside(p))
            clipped.push_back(p);
        prev = p;
    }
    return clipped;
}

Polygon Slab(const Polygon& polygon, size_t axis, int cell) {
    return Clip(Clip(polygon, axis, cell, true), axis, cell + 1, false);
}

std::pair<int, int> Range(const Polygon& polygon, size_t axis) {
    auto [lo, hi] =
        std::minmax_element(polygon.begin(), polygon.end(), [axis](const auto& a, const auto& b) {
            return a[axis] < b[axis];
        });
    const int first = static_cast<int>(std::floor((*lo)[axis]));
    return {first, std::max(first + 1, static_cast<int>(std::ceil((*hi)[axis])))};
}

template<class Visit>
void Raster(const Polygon& polygon, size_t axis, const Map& map, size_t& budget, Visit visit) {
    const auto [top, bottom] = Range(polygon, axis + 1);
    for (int y = top; y < bottom; ++y) {
        const auto row = Slab(polygon, axis + 1, y);
        const auto [left, right] = Range(row, axis);
        Check(static_cast<size_t>(right - left) <= budget,
              "material.texture: excessive UV coverage");
        budget -= static_cast<size_t>(right - left);
        for (int x = left; x < right; ++x)
            visit(map.Offset(x, y), row, x);
    }
}

template<class Visit>
void VisitTriangles(const cgltf_data& data,
                    const cgltf_material& material,
                    const Map& packed,
                    const Map& colour,
                    Visit sample) {
    for (size_t i = 0; i < data.meshes_count; ++i) {
        const auto& mesh = data.meshes[i];
        for (size_t j = 0; j < mesh.primitives_count; ++j) {
            const auto& primitive = mesh.primitives[j];
            if (primitive.material != &material)
                continue;
            const auto* indices = primitive.indices;
            Check(indices && indices->buffer_view && !indices->is_sparse && indices->count % 3 == 0,
                  "material.texture: expected indexed triangles");
            const auto* mr = packed.Uvs(primitive);
            const auto* rgb = colour.Uvs(primitive);
            Polygon triangle(3);
            for (size_t k = 0; k < indices->count; ++k) {
                const auto index = cgltf_accessor_read_index(indices, k);
                const auto [u, v] = packed.Read(mr, index);
                const auto [s, t] = colour.Read(rgb, index);
                auto& p = triangle[k % 3];
                p = {u, v, s, t};
                for (double value : p)
                    Check(std::abs(value) <= 1e9, "material.texture: invalid UV");
                if (k % 3 == 2)
                    sample(triangle);
            }
        }
    }
}

using Histogram = std::array<size_t, 256>;
double Rank(const Histogram& counts, size_t rank) {
    for (size_t i = 0; i < counts.size(); ++i) {
        if (rank <= counts[i])
            return static_cast<double>(i) / 255;
        rank -= counts[i];
    }
    throw std::runtime_error("material.texture: empty coverage");
}

double Linear(stbi_uc channel) {
    const double v = channel / 255.0;
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

void CheckFinish(const cgltf_data& data,
                 const cgltf_material& material,
                 const Json& pbr,
                 const Json& limits,
                 const Json& factor) {
    const Json m = pbr.value("metallicFactor", Json(1));
    const Json r = pbr.value("roughnessFactor", Json(1));
    Check(Unit(m) && m >= limits.value("metallic_min", 0.0) && m <= limits.at("metallic_max"),
          "material.metallic");
    Check(Unit(r), "material.roughness");
    Check(factor.is_array() && factor.size() == 4 &&
              std::all_of(factor.begin(), factor.end(), Unit),
          "material.luminance");
    const double metallic = m.get<double>(), roughness = r.get<double>();
    const double threshold = limits.value("luminance_when_metallic_above", -1.0);
    const auto& source = material.pbr_metallic_roughness;
    const Map packed(data, pbr, "metallicRoughnessTexture", source.metallic_roughness_texture);
    const Map colour(data, pbr, "baseColorTexture", source.base_color_texture);
    std::vector<bool> seen(static_cast<size_t>(packed.width * packed.height));
    std::vector<bool> check(static_cast<size_t>(colour.width * colour.height));
    Histogram greens{}, blues{};
    size_t count = 0, budget = 67108864;
    const bool sameGrid = colour.pixels && colour.coord == packed.coord &&
                          colour.width == packed.width && colour.height == packed.height &&
                          colour.s == packed.s && colour.t == packed.t;
    const auto colourCells = [&](const Polygon& polygon) {
        Raster(polygon, 2, colour, budget, [&](size_t i, const Polygon&, int) { check[i] = true; });
    };
    const auto sample = [&](const Polygon& triangle) {
        if (packed.pixels) {
            Raster(triangle, 0, packed, budget, [&](size_t i, const Polygon& row, int x) {
                const auto* pixel = packed.pixels + i * 4;
                if (!seen[i]) {
                    seen[i] = true;
                    ++greens[pixel[1]];
                    ++blues[pixel[2]];
                    ++count;
                }
                if (threshold >= 0 && metallic * (pixel[2] / 255.0) > threshold) {
                    if (!colour.pixels || sameGrid)
                        check[sameGrid ? i : 0] = true;
                    else
                        colourCells(Slab(row, 0, x));
                }
            });
        }
        if (colour.pixels && (threshold < 0 || (!packed.pixels && metallic > threshold)))
            colourCells(triangle);
    };

    if (!colour.pixels && (threshold < 0 || !packed.pixels))
        check[0] = metallic > threshold;
    if (packed.pixels || colour.pixels)
        VisitTriangles(data, material, packed, colour, sample);

    double median = 1, p5 = 1;
    if (packed.pixels) {
        Check(count > 0, "material.texture: no used texels");
        median = (Rank(greens, (count + 1) / 2) + Rank(greens, count / 2 + 1)) / 2;
        p5 = Rank(greens, (5 * count + 99) / 100);
        if (limits.contains("metallic_min"))
            Check(metallic * Rank(blues, 1) >= limits.at("metallic_min"),
                  "material.metallic: blue minimum");
        if (limits.contains("metallic_texture_p99_max"))
            Check(Rank(blues, (99 * count + 99) / 100) <= limits.at("metallic_texture_p99_max"),
                  "material.metallic: blue p99");
    }
    Check(roughness * median >= limits.at("roughness_median_min") &&
              roughness * median <= limits.value("roughness_median_max", 1.0) &&
              roughness * p5 >= limits.at("roughness_p5_min"),
          "material.roughness: median or p5");
    const double low = limits.at("luminance_min"), high = limits.value("luminance_max", 1.0);
    const auto weights = std::to_array<double>({.2126 * factor[0].get<double>(),
                                                .7152 * factor[1].get<double>(),
                                                .0722 * factor[2].get<double>()});
    for (size_t i = 0; i < check.size(); ++i) {
        if (!check[i])
            continue;
        const auto component = [&](size_t c) {
            return weights[c] * (colour.pixels ? Linear(colour.pixels[4 * i + c]) : 1);
        };
        const double luma = component(0) + component(1) + component(2);
        Check(luma + 1e-12 >= low && luma <= high + 1e-12, "material.luminance");
    }
}

// Each descriptor is [minimum, maximum, default]. An out-of-range default
// requires an explicit value (including a finite volume attenuation distance).
// The class preset only applies when the entire extension is absent.
void CompileLayers(const Json& table, const Json& limits, const Json& extensions, Json& record) {
    const auto& layers = table.at("layers");
    const auto& names = limits.at("layers");
    for (const auto& [extension, payload] : extensions.items()) {
        Check(std::any_of(names.begin(),
                          names.end(),
                          [&](const Json& name) {
                              return layers.at(name.get<std::string>()).at("extension") ==
                                     extension;
                          }),
              "material." + extension.substr(std::strlen("KHR_materials_")));
    }
    for (const auto& name : names) {
        const auto& layer = layers.at(name.get<std::string>());
        const auto extension = layer.at("extension").get<std::string>();
        const auto rule = "material." + extension.substr(std::strlen("KHR_materials_"));
        Check(extensions.contains(extension) || layer.contains("preset"), rule);
        const auto& values =
            extensions.contains(extension) ? extensions.at(extension) : layer.at("preset");
        const auto& fields = layer.at("fields");
        for (const auto& key : values.items())
            Check(fields.contains(key.key()), rule);
        for (const auto& [key, range] : fields.items()) {
            const auto& fallback = range.at(2);
            const auto& value = values.contains(key) ? values.at(key) : fallback;
            const double low = range.at(0), high = range.at(1);
            const auto valid = [low, high](const Json& v) {
                return v.is_number() && v >= low && v <= high;
            };
            if (fallback.is_array()) {
                Check(value.is_array() && value.size() == 3 &&
                          std::all_of(value.begin(), value.end(), valid) &&
                          *std::max_element(value.begin(), value.end()) >=
                              layer.value("peak_min", 0.0),
                      rule);
            } else {
                Check(valid(value), rule);
            }
            record[key] = value;
        }
    }
}

Json CheckMaterial(const cgltf_data& data,
                   size_t index,
                   const Json& material,
                   const Json& table,
                   bool static_glass_ok) {
    const auto name = material.value("name", "");
    const bool glass =
        name == "glass" ||
        (name.starts_with("glass_") && name.back() != '_' && name.find("__") == std::string::npos &&
         name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_", 6) == std::string::npos);
    const auto mode = material.value("alphaMode", "OPAQUE");
    Check(mode == "MASK" || mode == "BLEND" || mode == "OPAQUE", "material.alpha_mode");
    if (mode == "MASK" && material.contains("alphaCutoff"))
        Check(Unit(material.at("alphaCutoff")), "material.alpha_cutoff");
    Check(mode != "BLEND" || glass, "material.blend_not_glass");

    const auto extras = material.value("extras", Json::object());
    const auto kind = extras.contains("luminumbra_material_class")
                          ? extras.at("luminumbra_material_class")
                          : (glass ? Json("glass") : table.at("default"));
    const auto& classes = table.at("classes");
    Check(kind.is_string() && classes.contains(kind.get<std::string>()) &&
              (kind == "glass") == glass,
          "material.class");
    const auto& limits = classes.at(kind.get<std::string>());
    auto extensions = material.value("extensions", Json::object());
    Json record = {{"class", kind}};
    CompileEmission(
        material, extras, data.textures_count, table.at("emission"), extensions, record);
    const bool refractive = glass && static_glass_ok && mode == "BLEND" &&
                            extensions.contains(Luminumbra::KitGlassImport::kTransmission);
    if (refractive) {
        Luminumbra::KitGlassImport::Material decoded;
        Check(Luminumbra::KitGlassImport::Decode(material, data.textures_count, decoded, true),
              "material.glass_volume");
        if (decoded.uv >= 0) {
            for (size_t i = 0; i < data.meshes_count; ++i) {
                const auto& mesh = data.meshes[i];
                for (size_t j = 0; j < mesh.primitives_count; ++j) {
                    const auto& primitive = mesh.primitives[j];
                    if (primitive.material != &data.materials[index])
                        continue;
                    Check(cgltf_find_accessor(
                              &primitive, cgltf_attribute_type_texcoord, decoded.uv) != nullptr,
                          "material.glass_volume");
                }
            }
        }
    } else if (limits.contains("layers")) {
        CompileLayers(table, limits, extensions, record);
    } else {
        const auto& legacy = table.at("legacy_extensions");
        for (const auto& item : extensions.items())
            Check(std::find(legacy.begin(), legacy.end(), item.key()) != legacy.end(),
                  "extension.unsupported");
        for (const auto& forbidden : limits.at("forbid")) {
            const auto key = forbidden.get<std::string>();
            Check(!extensions.contains(key),
                  "material." + key.substr(std::strlen("KHR_materials_")));
        }
        if (extensions.contains("KHR_materials_specular")) {
            const Json specular =
                extensions.at("KHR_materials_specular").value("specularFactor", Json(1));
            Check(Unit(specular) && specular <= limits.value("specular_max", 1.0),
                  "material.specular");
        }
    }
    const auto pbr = material.value("pbrMetallicRoughness", Json::object());
    const auto factor = pbr.value("baseColorFactor", Json::array({1, 1, 1, 1}));
    if (glass) {
        Check(mode == "BLEND", "material.glass_not_blend");
        Check(!material.value("doubleSided", false), "material.glass_double_sided");
        Check(factor.is_array() && factor.size() == 4 && Unit(factor[3]) && factor[3] > 0 &&
                  (refractive || factor[3] < 1 ||
                   (pbr.contains("baseColorTexture") && pbr.at("baseColorTexture").is_object())),
              "material.glass_alpha");
    } else {
        CheckFinish(data, data.materials[index], pbr, limits, factor);
    }
    return record;
}

} // namespace

bool CompileKitMaterials(const cgltf_data& data, const std::string& output) {
    size_t index = 0;
    try {
        static const auto table = Json::parse(kFinishTable);
        // Read authored numbers as doubles. cgltf's rounded float factors can change
        // an inclusive comparison at a limit, and do not retain JSON scalar types.
        const auto doc = Json::parse(data.json, data.json + data.json_size);
        const Json empty = Json::array();
        const auto& materials = doc.contains("materials") ? doc.at("materials") : empty;
        Check(materials.is_array() && materials.size() == data.materials_count, "material.invalid");
        bool has_morph = false;
        for (size_t i = 0; i < data.meshes_count && !has_morph; ++i)
            for (size_t j = 0; j < data.meshes[i].primitives_count; ++j)
                if (data.meshes[i].primitives[j].targets_count > 0)
                    has_morph = true;
        const bool static_glass_ok =
            data.skins_count == 0 && data.animations_count == 0 && !has_morph;
        Json allowed = table.at("legacy_extensions");
        allowed.push_back(table.at("emission").at("extension"));
        const auto add_allowed = [&](const std::string& ext) {
            if (std::find(allowed.begin(), allowed.end(), ext) == allowed.end())
                allowed.push_back(ext);
        };
        const auto& classes = table.at("classes");
        for (const auto& material : materials) {
            if (static_glass_ok && material.is_object() && material.contains("extensions") &&
                material.at("extensions").is_object() &&
                material.at("extensions").contains(Luminumbra::KitGlassImport::kTransmission) &&
                material.value("alphaMode", "OPAQUE") == "BLEND" && material.contains("name") &&
                material.at("name").is_string() &&
                Luminumbra::KitGlassImport::GlassName(
                    material.at("name").get_ref<const std::string&>())) {
                for (const char* glass_ext : {Luminumbra::KitGlassImport::kTransmission,
                                              Luminumbra::KitGlassImport::kIor,
                                              Luminumbra::KitGlassImport::kVolume}) {
                    if (material.at("extensions").contains(glass_ext))
                        add_allowed(glass_ext);
                }
            }
            if (!material.contains("extras"))
                continue;
            const auto& extras = material.at("extras");
            if (!extras.contains("luminumbra_material_class"))
                continue;
            const auto& kind = extras.at("luminumbra_material_class");
            if (!kind.is_string() || !classes.contains(kind.get<std::string>()))
                continue;
            const auto& limits = classes.at(kind.get<std::string>());
            if (!limits.contains("layers"))
                continue;
            for (const auto& name : limits.at("layers")) {
                add_allowed(table.at("layers")
                                .at(name.get<std::string>())
                                .at("extension")
                                .get<std::string>());
            }
        }
        bool direct = false;
        for (const auto* field : {"extensionsUsed", "extensionsRequired"}) {
            if (!doc.contains(field))
                continue;
            Check(doc.at(field).is_array(), "extension.unsupported");
            for (const auto& name : doc.at(field)) {
                if (name == kTextureBc) {
                    Check(std::string_view(field) == "extensionsUsed",
                          "KTX2: direct BC forbidden in extensionsRequired");
                    direct = true;
                } else {
                    Check(name == "KHR_texture_basisu" ||
                              std::find(allowed.begin(), allowed.end(), name) != allowed.end(),
                          "extension.unsupported");
                }
            }
        }
        CheckExtensions(doc, allowed, doc);
        if (direct)
            ValidateDirectTextures(data);
        Json records = Json::array();
        for (; index < materials.size(); ++index) {
            auto record = CheckMaterial(data, index, materials[index], table, static_glass_ok);
            if (!output.empty())
                records.push_back(std::move(record));
        }
        if (!output.empty()) {
            const Json result = {{"schema", "luminumbra.kit_finishes.v1"},
                                 {"materials", std::move(records)}};
            std::ofstream file(output, std::ios::binary);
            file << result.dump() << '\n';
            file.close();
            Check(file.good(), "material.write");
        }
        return true;
    } catch (const std::exception& error) {
        std::cerr << "Kit material " << index << ": " << error.what() << '\n';
        return false;
    }
}
bool ValidateKitMaterials(const cgltf_data& data) {
    return CompileKitMaterials(data, {});
}
} // namespace Luminumbra::Kit
