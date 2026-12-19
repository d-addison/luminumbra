#include "KitTextures.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <cgltf.h>
#include <encoder/basisu_comp.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

namespace Luminumbra::Kit {
namespace {
using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;
using Json = nlohmann::json;

void Check(bool ok, const char* error) {
    if (!ok)
        throw std::runtime_error(error);
}

const char* Name(MapKind kind) {
    switch (kind) {
        case MapKind::Color:
            return "color";
        case MapKind::Emissive:
            return "emissive";
        case MapKind::Normal:
            return "normal";
        case MapKind::Orm:
            return "orm";
    }
    throw std::invalid_argument("Unknown map kind");
}

Bytes Encode(const basisu::image& image, MapKind kind, bool uastc) {
    static const bool ready = basisu::basisu_encoder_init();
    Check(ready, "Basis encoder unavailable");
    basisu::job_pool jobs(1);
    basisu::basis_compressor_params params;
    params.m_pJob_pool = &jobs;
    params.m_multithreading = false;
    params.m_status_output = false;
    params.m_source_images.push_back(image);
    params.m_create_ktx2_file = true;
    // Neither BasisLZ nor a default Zstd frame detects every damaged block.
    // Reserve a KTX metadata entry for a digest of the codebook and mip data.
    const std::string placeholder(64, '0');
    basist::ktx2_add_key_value(params.m_ktx2_key_values, kPayloadKey, placeholder);
    params.m_uastc = uastc;
    params.m_perceptual = Srgb(kind);
    params.m_ktx2_srgb_transfer_func = Srgb(kind);
    params.m_mip_gen = true;
    params.m_mip_srgb = Srgb(kind);
    params.m_mip_renormalize = kind == MapKind::Normal;
    params.m_mip_filter = "box";
    params.m_mip_wrapping = false;
    if (uastc) {
        params.m_pack_uastc_ldr_4x4_flags = basisu::cPackUASTCLevelSlower;
        params.m_ktx2_uastc_supercompression = basist::KTX2_SS_ZSTANDARD;
        params.m_ktx2_zstd_supercompression_level = 6;
    } else {
        params.m_etc1s_quality_level = 200;
    }
    basisu::basis_compressor encoder;
    Check(encoder.init(params) && encoder.process() == basisu::basis_compressor::cECSuccess,
          "Basis encoding failed");
    const auto& result = encoder.get_output_ktx2_file();
    Bytes bytes(result.begin(), result.end());
    // The glTF data maps have no colour primaries. Basis defaults to BT.709.
    if (!Srgb(kind)) {
        const auto dfd = basisu::read_le_dword(bytes.data() + 48);
        bytes.at(dfd + 13) = 0;
    }
    const auto start = basisu::read_le_dword(bytes.data() + 56);
    const auto end = start + basisu::read_le_dword(bytes.data() + 60);
    Check(start < end && end < bytes.size(), "Invalid Basis metadata");
    const auto field = std::search(
        bytes.begin() + start, bytes.begin() + end, placeholder.begin(), placeholder.end());
    Check(field != bytes.begin() + end, "Missing Basis digest field");
    const auto digest = Authoring::Detail::Sha256(View(bytes).subspan(end));
    std::copy(digest.begin(), digest.end(), field);
    return bytes;
}

// Mip zero in the original byte domain. Check each channel on its own so
// constant alpha or unused channels cannot hide damaged normals or roughness.
bool WithinError(View png, View decoded, MapKind kind) {
    Check(png.size() == decoded.size(), "Basis round-trip extent mismatch");
    for (std::size_t c = 0; c < 4; ++c) {
        std::uint64_t squared = 0;
        for (auto i = c; i < png.size(); i += 4) {
            const int delta = png[i] - decoded[i];
            squared += static_cast<unsigned>(delta * delta);
        }
        const auto bound = c == 3 ? 4u : Srgb(kind) ? 10u : 8u;
        if (squared > png.size() / 4 * bound * bound)
            return false;
    }
    return true;
}

Bytes Compress(View png, MapKind kind) {
    int width = 0, height = 0;
    Check(png.size() >= 33 && png.size() <= 512u * 1024 * 1024 &&
              std::memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) == 0 &&
              stbi_info_from_memory(
                  png.data(), static_cast<int>(png.size()), &width, &height, nullptr) &&
              width > 0 && height > 0 && width <= 16384 && height <= 16384 &&
              width * height <= 16777216,
          "Expected embedded PNG up to 16M pixels");
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
        stbi_load_from_memory(
            png.data(), static_cast<int>(png.size()), &width, &height, nullptr, 4),
        stbi_image_free);
    Check(rgba != nullptr, "Cannot decode PNG");
    const View pixels(rgba.get(), static_cast<std::size_t>(width * height) * 4);
    const basisu::image image(
        rgba.get(), static_cast<unsigned>(width), static_cast<unsigned>(height), 4);
    if (Srgb(kind) && !image.has_alpha()) {
        auto encoded = Encode(image, kind, false);
        if (WithinError(pixels, Transcode(encoded, kind).mips.front().rgba8, kind))
            return encoded;
    }
    auto encoded = Encode(image, kind, true);
    Check(WithinError(pixels, Transcode(encoded, kind).mips.front().rgba8, kind),
          "KTX2: exceeds per-channel round-trip error budget");
    return encoded;
}

void Save(const std::string& path, View data) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
    stream.close();
    Check(stream.good(), "Cannot write kit texture output");
}

View Embedded(const cgltf_image* image, std::string_view type) {
    Check(image && !image->uri && image->mime_type && image->mime_type == type &&
              image->buffer_view && image->buffer_view->buffer &&
              image->buffer_view->offset <= image->buffer_view->buffer->size &&
              image->buffer_view->size <=
                  image->buffer_view->buffer->size - image->buffer_view->offset &&
              cgltf_buffer_view_data(image->buffer_view),
          "KTX2: invalid embedded image");
    return {cgltf_buffer_view_data(image->buffer_view), image->buffer_view->size};
}

std::size_t Size(const Rendering::StaticTexture& texture) {
    std::size_t bytes = 0;
    for (const auto& mip : texture.mips)
        bytes += mip.rgba8.size();
    return bytes;
}
} // namespace

std::span<const std::uint8_t> EmbeddedBasis(const cgltf_image* image) {
    return Embedded(image, "image/ktx2");
}

bool WriteKitTextures(const cgltf_data& data, const std::string& output) {
    try {
        Json maps = Json::array(), bindings = Json::array();
        std::set<const cgltf_texture*> bound;
        std::map<std::pair<std::size_t, MapKind>, std::size_t> unique;
        for (std::size_t i = 0; i < data.materials_count; ++i) {
            const auto& material = data.materials[i];
            const auto& pbr = material.pbr_metallic_roughness;
            const auto bind = [&](const cgltf_texture_view& slot, const char* role, MapKind kind) {
                const auto* texture = slot.texture;
                if (!texture)
                    return;
                bound.insert(texture);
                const auto* image = texture->has_basisu ? texture->basisu_image : texture->image;
                Check(image != nullptr, "Missing kit texture image");
                const auto index = static_cast<std::size_t>(image - data.images);
                const auto [entry, inserted] = unique.emplace(std::pair{index, kind}, maps.size());
                bindings.push_back({{"material", i},
                                    {"role", role},
                                    {"map", entry->second},
                                    {"texCoord", slot.texcoord}});
                if (const auto* sampler = texture->sampler)
                    bindings.back()["sampler"] = {
                        sampler->wrap_s,
                        sampler->wrap_t,
                        sampler->min_filter ? static_cast<int>(sampler->min_filter) : 9987,
                        sampler->mag_filter ? static_cast<int>(sampler->mag_filter) : 9729};
                if (!inserted)
                    return;
                const auto source =
                    texture->has_basisu ? EmbeddedBasis(image) : Embedded(image, "image/png");
                const auto encoded = texture->has_basisu ? Bytes(source.begin(), source.end())
                                                         : Compress(source, kind);
                const std::string suffix = "." + std::to_string(entry->second) + ".ktx2";
                const auto desktop = Transcode(encoded, kind, {true, true, true});
                maps.push_back({{"image", index},
                                {"kind", Name(kind)},
                                {"suffix", suffix},
                                {"source_bytes", source.size()},
                                {"sha256", Authoring::Detail::Sha256(encoded)},
                                {"ktx2_bytes", encoded.size()},
                                {"rgba8_bytes", Size(Transcode(encoded, kind))},
                                {"desktop_bytes", Size(desktop)},
                                {"levels", desktop.mips.size()}});
                Save(output + suffix, encoded);
            };
            bind(pbr.base_color_texture, "baseColorTexture", MapKind::Color);
            bind(pbr.metallic_roughness_texture, "metallicRoughnessTexture", MapKind::Orm);
            bind(material.normal_texture, "normalTexture", MapKind::Normal);
            bind(material.occlusion_texture, "occlusionTexture", MapKind::Orm);
            bind(material.emissive_texture, "emissiveTexture", MapKind::Emissive);
        }
        for (std::size_t i = 0; i < data.textures_count; ++i) {
            const auto& texture = data.textures[i];
            if (texture.has_basisu)
                Check(bound.contains(&texture), "KTX2: unbound texture");
        }
        const Json index{
            {"schema", "luminumbra.kit_textures.v1"}, {"maps", maps}, {"bindings", bindings}};
        const auto text = index.dump(2) + "\n";
        Save(output + ".textures.json",
             {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
        return true;
    } catch (const std::exception& error) {
        std::cerr << "Kit texture: " << error.what() << '\n';
        return false;
    }
}

bool TextureCommand(int argc, char* argv[]) {
    try {
        Check(argc == 5, "Expected --decode-ktx2 KIND INPUT OUTPUT");
        std::ifstream file(argv[3], std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        Check(size > 0 && size <= 512 * 1024 * 1024, "KTX2: invalid input size");
        Bytes bytes(static_cast<std::size_t>(size));
        file.seekg(0);
        file.read(reinterpret_cast<char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        Check(file.good(), "KTX2: input read failed");
        for (auto kind : {MapKind::Color, MapKind::Emissive, MapKind::Normal, MapKind::Orm}) {
            if (std::string_view(argv[2]) == Name(kind)) {
                Save(argv[4], Transcode(bytes, kind).mips.front().rgba8);
                return true;
            }
        }
        throw std::invalid_argument("KTX2: invalid map kind");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return false;
    }
}
} // namespace Luminumbra::Kit
