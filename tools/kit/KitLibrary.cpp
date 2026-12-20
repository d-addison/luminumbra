#include "KitLibrary.h"
#include "KitFinish.h"
#include "KitLod.h"
#include "luminumbra_client/rendering/static_scene/MaterialLibrary.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <cgltf.h>
#include <nlohmann/json.hpp>

#include <fstream>
#include <iostream>
#include <stdexcept>

namespace Luminumbra::Kit {
namespace {
using Json = nlohmann::json;
constexpr auto key = "luminumbra_matlib";

void Check(bool valid, const char* rule) {
    if (!valid)
        throw std::invalid_argument(rule);
}

void CheckUv(const cgltf_primitive& primitive, bool trim) {
    const auto* uv = cgltf_find_accessor(&primitive, cgltf_attribute_type_texcoord, 0);
    Check(uv && !uv->is_sparse && uv->buffer_view && uv->type == cgltf_type_vec2 &&
              uv->component_type == cgltf_component_type_r_32f,
          "matlib.uv");
    if (trim) {
        for (size_t i = 0; i < uv->count; ++i) {
            float point[2]{};
            Check(cgltf_accessor_read_float(uv, i, point, 2) && point[1] >= 0 && point[1] <= 1,
                  "matlib.uv");
        }
    }
}
} // namespace

bool LibraryImport::Validate(const cgltf_data& data, bool kit, const LibraryOptions& options) {
    try {
        // cgltf stores string extras without their quotes. Only objects
        // can carry references, and other extras belong to the old importer.
        bool linked = false;
        for (size_t i = 0; i < data.materials_count; ++i) {
            const auto* extras = data.materials[i].extras.data;
            if (extras && *extras == '{' && Json::parse(extras, nullptr, false).contains(key)) {
                linked = true;
                break;
            }
        }
        if (!linked)
            return !kit || ValidateKitMaterials(data);

        Check(kit && !options.directory.empty(), "matlib.required");
        Check(!data.skins_count && !data.animations_count && !data.images_count &&
                  !data.textures_count && !data.extensions_used_count &&
                  !data.extensions_required_count,
              "matlib.profile");
        const auto library =
            Rendering::MaterialLibrary::Load(options.directory, options.pin, options.registry);
        const auto doc = Json::parse(
            data.json, data.json + data.json_size, [](int, Json::parse_event_t event, Json& value) {
                Check(event != Json::parse_event_t::key || value != "extensions", "matlib.profile");
                return true;
            });
        const auto& materials = doc.at("materials");
        Check(materials.is_array() && materials.size() == data.materials_count, "matlib.material");
        for (const auto& row : materials) {
            const auto name = row.value("name", "");
            Check(!name.empty() && name != "glass" && !name.starts_with("glass_") &&
                      row.contains("extras") &&
                      row.size() == (row.contains("alphaMode") ? 3u : 2u) &&
                      row.value("alphaMode", "OPAQUE") == "OPAQUE",
                  "matlib.material");
            const auto& extras = row.at("extras");
            Check(extras.size() == 2 && extras.contains(key) &&
                      extras.contains("luminumbra_material_class"),
                  "matlib.material");
            const auto& ref = extras.at(key);
            Check(ref.contains("sha256") && ref.at("sha256") == options.pin, "matlib.pin");
            Check(ref.contains("id") && ref.at("id").is_string(), "matlib.id");
            Check(ref.size() == (ref.contains("strip") ? 3u : 2u) &&
                      (!ref.contains("strip") ||
                       (ref.at("strip").is_string() && ref.at("strip") != "")),
                  "matlib.strip");
            auto& slot =
                references.emplace_back(ref.at("id").get<std::string>(), ref.value("strip", ""));
            const auto& surface = library.Resolve(slot.id, slot.strip);
            Check(extras.at("luminumbra_material_class") == surface.finish, "matlib.finish");
        }
        for (size_t i = 0; i < data.meshes_count; ++i) {
            const auto& mesh = data.meshes[i];
            for (size_t j = 0; j < mesh.primitives_count; ++j) {
                const auto& primitive = mesh.primitives[j];
                Check(primitive.material && !primitive.targets_count, "matlib.material");
                const auto index = cgltf_material_index(&data, primitive.material);
                CheckUv(primitive, !references.at(index).strip.empty());
            }
        }
        return true;
    } catch (const std::exception& error) {
        std::cerr << "Kit matlib: " << error.what() << '\n';
        return false;
    }
}

bool LibraryImport::Write(const std::string& mesh,
                          const std::string& pin,
                          std::span<const LodPrimitive> draws,
                          size_t indexCount) const {
    if (references.empty())
        return true;
    if (draws.empty() || draws.size() > 65536)
        return false;
    std::ifstream input(mesh, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > 256 * 1024 * 1024)
        return false;
    std::vector<std::uint8_t> bytes(static_cast<size_t>(size));
    if (!input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size))
        return false;
    Json bindings = Json::array();
    size_t start = 0;
    for (const auto& draw : draws) {
        if (draw.material < 0 || static_cast<size_t>(draw.material) >= references.size() ||
            draw.indexEnd <= start || draw.indexEnd > indexCount || draw.indexEnd % 3 != 0)
            return false;
        const auto& slot = references[static_cast<size_t>(draw.material)];
        bindings.push_back(
            {{"id", slot.id}, {"strip", slot.strip}, {"count", draw.indexEnd - start}});
        start = draw.indexEnd;
    }
    if (start != indexCount)
        return false;
    const Json manifest{{"schema", "luminumbra.matlib.draws.v2"},
                        {"base_color_space", "srgb"},
                        {"sha256", pin},
                        {"mesh_sha256", Authoring::Detail::Sha256(bytes)},
                        {"ranges", bindings}};
    const auto text = manifest.dump();
    if (text.size() > 1024 * 1024)
        return false;
    std::ofstream out(mesh + ".matlib.json", std::ios::binary);
    out << text;
    out.close();
    return static_cast<bool>(out);
}
} // namespace Luminumbra::Kit
