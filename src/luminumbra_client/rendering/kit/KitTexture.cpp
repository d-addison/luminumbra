#include "KitTexture.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <transcoder/basisu_transcoder.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string_view>

namespace Luminumbra::Kit {
namespace {
using Rendering::StaticStorage;
using Format = basist::transcoder_texture_format;

void Require(bool valid, const char* message) {
    if (!valid)
        throw std::runtime_error(message);
}

template<class T>
T Read(std::span<const std::uint8_t> bytes, std::size_t offset) {
    Require(offset <= bytes.size() && bytes.size() - offset >= sizeof(T), "KTX2: truncated index");
    T value;
    std::copy_n(bytes.data() + offset, sizeof(T), reinterpret_cast<std::uint8_t*>(&value));
    return value;
}

// This pinned Basis reader converts packed fields to uint32_t, even for
// 64-bit KTX2 offsets. Reject high bits before the reader can truncate them.
std::uint32_t Narrow(const basisu::packed_uint<8>& field) {
    Require(basisu::read_le_dword(field.m_bytes + 4) == 0, "KTX2: oversized 64-bit range");
    return basisu::read_le_dword(field.m_bytes);
}

// Check 64-bit ranges without addition wrap and bound decompression before
// passing any index, level or codebook to Basis. KTX stores small mips first.
void CheckContainer(std::span<const std::uint8_t> bytes) {
    using Header = basist::ktx2_header;
    using Level = basist::ktx2_level_index;
    const auto h = Read<Header>(bytes, 0);
    const std::uint32_t w = h.m_pixel_width, height = h.m_pixel_height;
    Require(bytes.size() <= 512u * 1024 * 1024 && h.m_vk_format == 0 && h.m_type_size == 1 && w &&
                height && w <= 16384 && height <= 16384 && w * height <= 16777216 &&
                !h.m_pixel_depth && !h.m_layer_count && h.m_face_count == 1,
            "KTX2: expected bounded 2D Basis texture");
    const auto levels = static_cast<std::uint32_t>(std::bit_width(std::max(w, height)));
    Require(h.m_level_count == levels, "KTX2: expected full mip chain");
    std::uint64_t end = sizeof(Header) + levels * sizeof(Level);
    const auto section = [&](std::uint64_t offset, std::uint64_t size) {
        Require(size && offset >= end && offset <= bytes.size() && size <= bytes.size() - offset,
                "KTX2: truncated or overlapping data");
        end = offset + size;
    };
    section(h.m_dfd_byte_offset, h.m_dfd_byte_length);
    if (h.m_kvd_byte_length)
        section(h.m_kvd_byte_offset, h.m_kvd_byte_length);
    const bool etc = h.m_supercompression_scheme == basist::KTX2_SS_BASISLZ;
    const auto sgd = Narrow(h.m_sgd_byte_offset), length = Narrow(h.m_sgd_byte_length);
    using Codebook = basist::ktx2_etc1s_global_data_header;
    using Slice = basist::ktx2_etc1s_image_desc;
    if (etc) {
        section(sgd, length);
        const auto book = Read<Codebook>(bytes, sgd);
        Require(sizeof(Codebook) + levels * sizeof(Slice) + book.m_endpoints_byte_length +
                            book.m_selectors_byte_length + book.m_tables_byte_length ==
                        length &&
                    !book.m_extended_byte_length,
                "KTX2: invalid ETC1S codebook");
    } else {
        Require(!length && !sgd &&
                    (h.m_supercompression_scheme == basist::KTX2_SS_NONE ||
                     h.m_supercompression_scheme == basist::KTX2_SS_ZSTANDARD),
                "KTX2: unsupported supercompression");
    }
    for (auto i = levels; i > 0; --i) {
        const auto level = Read<Level>(bytes, sizeof(Header) + (i - 1) * sizeof(Level));
        const auto levelSize = Narrow(level.m_byte_length);
        section(Narrow(level.m_byte_offset), levelSize);
        if (etc) {
            const auto slice = Read<Slice>(bytes, sgd + sizeof(Codebook) + (i - 1) * sizeof(Slice));
            Require(!slice.m_rgb_slice_byte_offset && slice.m_rgb_slice_byte_length &&
                        slice.m_rgb_slice_byte_length <= levelSize &&
                        slice.m_alpha_slice_byte_length ==
                            levelSize - slice.m_rgb_slice_byte_length &&
                        (!slice.m_alpha_slice_byte_length ||
                         slice.m_alpha_slice_byte_offset == slice.m_rgb_slice_byte_length),
                    "KTX2: invalid ETC1S slice");
        }
        const auto blocks = [](std::uint32_t n) {
            return (std::max(1u, n) + 3) / 4;
        };
        const auto size = 16u * blocks(w >> (i - 1)) * blocks(height >> (i - 1));
        Require(Narrow(level.m_uncompressed_byte_length) == (etc ? 0u : size) &&
                    (h.m_supercompression_scheme != basist::KTX2_SS_NONE || levelSize == size),
                "KTX2: invalid level size");
    }
    Require(end == bytes.size(), "KTX2: trailing data");
}

Format ChooseFormat(const basist::ktx2_transcoder& source, MapKind kind, TextureSupport caps) {
    if (kind == MapKind::Normal && caps.bc5)
        return Format::cTFBC5_RG;
    if (source.is_etc1s() && !source.get_has_alpha() && caps.bc1)
        return Format::cTFBC1_RGB;
    return caps.bc7 ? Format::cTFBC7_RGBA : Format::cTFRGBA32;
}
} // namespace

Rendering::StaticTexture
Transcode(std::span<const std::uint8_t> bytes, MapKind kind, TextureSupport support) {
    CheckContainer(bytes);
    static const bool initialized = [] {
        basist::basisu_transcoder_init();
        return true;
    }();
    basist::ktx2_transcoder source;
    Require(initialized && source.init(bytes.data(), static_cast<std::uint32_t>(bytes.size())),
            "KTX2: corrupt Basis header or level index");
    if (const auto* expected = source.find_key(kPayloadKey)) {
        const auto& header = source.get_header();
        const auto payload = header.m_kvd_byte_offset + header.m_kvd_byte_length;
        const auto digest = Authoring::Detail::Sha256(bytes.subspan(payload));
        Require(expected->size() >= digest.size() &&
                    std::equal(digest.begin(), digest.end(), expected->begin()),
                "KTX2: payload SHA-256 mismatch");
    }
    const bool srgb = Srgb(kind);
    Require((source.is_uastc() || (srgb && source.is_etc1s())) &&
                source.is_etc1s() ==
                    (source.get_header().m_supercompression_scheme == basist::KTX2_SS_BASISLZ) &&
                source.get_dfd_transfer_func() == (srgb ? basist::KTX2_KHR_DF_TRANSFER_SRGB
                                                        : basist::KTX2_KHR_DF_TRANSFER_LINEAR) &&
                !source.get_dfd_flags(),
            "KTX2: wrong codec or transfer function for map");
    // Compare the stored value bytes; a key value need not be NUL-terminated.
    const auto* orientation = source.find_key("KTXorientation");
    const auto rightDown = [](const basisu::uint8_vec& value) {
        const std::string_view text(reinterpret_cast<const char*>(value.data()), value.size());
        return text == "rd" || text == std::string_view("rd\0", 3);
    };
    Require((!orientation || rightDown(*orientation)) && !source.find_key("KTXswizzle"),
            "KTX2: unsupported orientation or swizzle");
    Require(source.start_transcoding(), "KTX2: corrupt Basis data");
    const auto format = ChooseFormat(source, kind, support);
    Rendering::StaticTexture texture;
    texture.encoding = srgb ? Rendering::StaticEncoding::Srgb : Rendering::StaticEncoding::Linear;
    if (format == Format::cTFBC1_RGB)
        texture.storage = StaticStorage::Bc1;
    if (format == Format::cTFBC5_RG)
        texture.storage = StaticStorage::Bc5;
    if (format == Format::cTFBC7_RGBA)
        texture.storage = StaticStorage::Bc7;
    for (std::uint32_t i = 0; i < source.get_levels(); ++i) {
        const auto w = std::max(1u, source.get_width() >> i);
        const auto h = std::max(1u, source.get_height() >> i);
        const auto count = format == Format::cTFRGBA32 ? w * h : ((w + 3) / 4) * ((h + 3) / 4);
        auto& mip = texture.mips.emplace_back();
        mip.width = w;
        mip.height = h;
        mip.rgba8.resize(count * basist::basis_get_bytes_per_block_or_pixel(format));
        Require(
            source.transcode_image_level(i, 0, 0, mip.rgba8.data(), count, format, 0, 0, 0, 0, 1),
            "KTX2: corrupt Basis mip data");
    }
    return texture;
}

void LoadTextures(Rendering::StaticMaterial& material,
                  const std::filesystem::path& mesh,
                  std::size_t materialIndex,
                  TextureSupport support) {
    using namespace Rendering;
    constexpr auto roles = std::to_array<std::string_view>({"baseColorTexture",
                                                            "metallicRoughnessTexture",
                                                            "normalTexture",
                                                            "occlusionTexture",
                                                            "emissiveTexture"});
    constexpr auto kinds = std::to_array<MapKind>(
        {MapKind::Color, MapKind::Orm, MapKind::Normal, MapKind::Orm, MapKind::Emissive});
    const auto read = [&](const std::string& suffix, std::uint64_t limit) {
        auto path = mesh;
        path += suffix;
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        Require(size > 0 && static_cast<std::uint64_t>(size) <= limit,
                "KTX2: missing or oversized sidecar");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        input.seekg(0);
        input.read(reinterpret_cast<char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        Require(input.good(), "KTX2: truncated sidecar");
        return bytes;
    };
    const auto index = nlohmann::json::parse(read(".textures.json", 4u * 1024 * 1024));
    Require(index.at("schema") == "luminumbra.kit_textures.v1" && !material.identity.empty() &&
                index.at("maps").is_array() && index.at("bindings").is_array(),
            "KTX2: invalid kit texture index");
    decltype(material.textures) result{};
    std::map<std::pair<std::size_t, MapKind>, std::shared_ptr<const StaticTexture>> loaded;
    for (const auto& binding : index.at("bindings")) {
        if (binding.at("material") != materialIndex)
            continue;
        const auto name = binding.at("role").get<std::string>();
        const auto it = std::find(roles.begin(), roles.end(), name);
        Require(it != roles.end() && binding.at("map").is_number_unsigned(),
                "KTX2: invalid map binding");
        const auto slot = static_cast<std::size_t>(it - roles.begin());
        auto& target = result[slot];
        Require(!target.texture, "KTX2: duplicate map binding");
        const auto map = binding.at("map").get<std::size_t>();
        auto& texture = loaded[{map, kinds[slot]}];
        if (!texture) {
            const auto suffix = "." + std::to_string(map) + ".ktx2";
            const auto& row = index.at("maps").at(map);
            const auto bytes = read(suffix, 512u * 1024 * 1024);
            Require(row.at("suffix") == suffix && row.at("ktx2_bytes") == bytes.size() &&
                        row.at("sha256") == Authoring::Detail::Sha256(bytes),
                    "KTX2: invalid sidecar size, name or SHA-256");
            auto value = Transcode(bytes, kinds[slot], support);
            // Separate GPU encodings while sharing an atlas across materials.
            value.identity = "ktx2/" + row.at("sha256").get<std::string>() + "/" +
                             std::to_string(static_cast<unsigned>(value.storage));
            texture = std::make_shared<StaticTexture>(std::move(value));
        }
        target.texture = texture;
        target.source_uv_set = binding.at("texCoord").get<std::uint32_t>();
        if (binding.contains("sampler")) {
            const auto& s = binding.at("sampler");
            target.sampler = {s.at(0).get<std::uint32_t>(),
                              s.at(1).get<std::uint32_t>(),
                              s.at(2).get<std::uint32_t>(),
                              s.at(3).get<std::uint32_t>()};
        }
    }
    material.textures = std::move(result);
}
} // namespace Luminumbra::Kit
