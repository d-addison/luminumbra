#include "KitTexture.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <encoder/basisu_gpu_texture.h>
#include <transcoder/basisu_transcoder.h>
#include <zstd/zstd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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

// Direct BC profile per map kind: Vulkan format, KHR data format model and
// block bytes. The formats are BC7_SRGB, BC7_UNORM, BC5_UNORM, BC4_UNORM and
// BC6H_UFLOAT.
struct Direct {
    std::uint32_t vk;
    std::uint8_t model;
    std::uint32_t block;
    StaticStorage storage;
};

Direct DirectProfile(MapKind kind) {
    switch (kind) {
        case MapKind::Color:
        case MapKind::Emissive:
            return {146, 134, 16, StaticStorage::Bc7};
        case MapKind::Orm:
            return {145, 134, 16, StaticStorage::Bc7};
        case MapKind::Normal:
            return {141, 132, 16, StaticStorage::Bc5};
        case MapKind::Mask:
            return {139, 131, 8, StaticStorage::Bc4};
        case MapKind::Hdr:
            return {143, 133, 16, StaticStorage::Bc6h};
    }
    throw std::invalid_argument("Unknown map kind");
}

constexpr auto kNames =
    std::to_array<std::string_view>({"color", "normal", "orm", "emissive", "mask", "hdr"});

// Check 64-bit ranges without addition wrap and bound decompression before
// passing any index, level or codebook to Basis. KTX stores small mips first.
// Basis payloads have a zero format; direct payloads have Zstd BC levels.
void CheckContainer(std::span<const std::uint8_t> bytes, std::uint32_t vk, std::uint32_t block) {
    using Header = basist::ktx2_header;
    using Level = basist::ktx2_level_index;
    const auto h = Read<Header>(bytes, 0);
    const std::uint32_t w = h.m_pixel_width, height = h.m_pixel_height;
    Require(bytes.size() <= 512u * 1024 * 1024 && h.m_vk_format == vk && h.m_type_size == 1 && w &&
                height && w <= 16384 && height <= 16384 && w * height <= 16777216 &&
                !h.m_pixel_depth && !h.m_layer_count && h.m_face_count == 1,
            "KTX2: expected bounded 2D texture");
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
    const bool etc = !vk && h.m_supercompression_scheme == basist::KTX2_SS_BASISLZ;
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
                    ((!vk && h.m_supercompression_scheme == basist::KTX2_SS_NONE) ||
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
        const auto size = block * blocks(w >> (i - 1)) * blocks(height >> (i - 1));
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

// CPU fallback where a backend lacks the BC format: RGBA8, or RGBA16F for
// HDR. BC5 rebuilds normal Z and BC4 replicates the mask, as GPUs sample them.
std::vector<std::uint8_t> Decode(std::span<const std::uint8_t> blocks,
                                 std::uint32_t width,
                                 std::uint32_t height,
                                 MapKind kind) {
    const bool hdr = kind == MapKind::Hdr;
    const std::size_t pixel = hdr ? 8 : 4, step = DirectProfile(kind).block;
    const std::uint32_t across = (width + 3) / 4;
    std::vector<std::uint8_t> result(pixel * width * height);
    for (std::size_t b = 0; b * step < blocks.size(); ++b) {
        const auto* block = blocks.data() + b * step;
        std::array<basisu::color_rgba, 16> ldr{};
        std::array<basist::half_float, 48> rgb{};
        if (hdr) {
            Require(basisu::unpack_bc6h(block, rgb.data(), false), "KTX2: corrupt BC6H block");
        } else if (kind == MapKind::Mask) {
            basisu::unpack_bc4(block, &ldr[0].r, sizeof(basisu::color_rgba));
        } else if (kind == MapKind::Normal) {
            basisu::unpack_bc5(block, ldr.data());
        } else {
            Require(basisu::unpack_bc7(block, ldr.data()), "KTX2: corrupt BC7 block");
        }
        const auto x0 = static_cast<std::uint32_t>(b % across) * 4;
        const auto y0 = static_cast<std::uint32_t>(b / across) * 4;
        for (std::uint32_t y = 0; y < 4 && y0 + y < height; ++y) {
            for (std::uint32_t x = 0; x < 4 && x0 + x < width; ++x) {
                auto* target = result.data() + pixel * ((y0 + y) * std::size_t{width} + x0 + x);
                if (hdr) {
                    const auto* source = rgb.data() + 12 * y + 3 * x;
                    const std::array<basist::half_float, 4> value{
                        source[0], source[1], source[2], 0x3C00};
                    std::memcpy(target, value.data(), pixel);
                    continue;
                }
                auto& texel = ldr[4 * y + x];
                if (kind == MapKind::Mask) {
                    texel.g = texel.b = texel.r;
                    texel.a = 255;
                }
                if (kind == MapKind::Normal) {
                    const float nx = texel.r / 127.5f - 1, ny = texel.g / 127.5f - 1;
                    const float nz = std::sqrt(std::max(0.0f, 1 - nx * nx - ny * ny));
                    texel.b = static_cast<std::uint8_t>(std::lround(nz * 127.5f + 127.5f));
                    texel.a = 255;
                }
                target[0] = texel.r;
                target[1] = texel.g;
                target[2] = texel.b;
                target[3] = texel.a;
            }
        }
    }
    return result;
}

std::string_view Trim(std::string_view value) {
    return value.ends_with('\0') ? value.substr(0, value.size() - 1) : value;
}

Rendering::StaticTexture
TranscodeDirect(std::span<const std::uint8_t> bytes, MapKind kind, TextureSupport support) {
    constexpr auto identifier = std::to_array<std::uint8_t>(
        {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'});
    Require(bytes.size() >= identifier.size() &&
                std::equal(identifier.begin(), identifier.end(), bytes.begin()),
            "KTX2: invalid identifier");
    const auto profile = DirectProfile(kind);
    const auto header = Read<basist::ktx2_header>(bytes, 0);
    Require(header.m_vk_format == profile.vk, "KTX2: BC format does not match map kind");
    CheckContainer(bytes, profile.vk, profile.block);
    const auto descriptor = DirectDescriptor(kind);
    const std::uint32_t dfd = header.m_dfd_byte_offset;
    Require(header.m_dfd_byte_length == descriptor.size() &&
                std::equal(descriptor.begin(), descriptor.end(), bytes.begin() + dfd),
            "KTX2: data format descriptor does not match map kind");
    // Each key/value entry is a length, a NUL-terminated key and a value,
    // padded to four bytes. Keys must be unique.
    const std::uint32_t kvdOffset = header.m_kvd_byte_offset, kvdLength = header.m_kvd_byte_length;
    const auto kvd = kvdLength ? bytes.subspan(kvdOffset, kvdLength) : bytes.subspan(0, 0);
    std::map<std::string_view, std::string_view> keys;
    for (std::size_t at = 0; at < kvd.size();) {
        const auto length = Read<std::uint32_t>(kvd, at);
        at += sizeof(length);
        Require(length <= kvd.size() - at, "KTX2: truncated metadata");
        const std::string_view entry(reinterpret_cast<const char*>(kvd.data() + at), length);
        const auto split = entry.find('\0');
        Require(split != 0 && split != std::string_view::npos &&
                    keys.emplace(entry.substr(0, split), Trim(entry.substr(split + 1))).second,
                "KTX2: invalid metadata");
        at += (length + 3) / 4 * 4;
        Require(at <= kvd.size(), "KTX2: truncated metadata");
    }
    const auto orientation = keys.find("KTXorientation");
    Require((orientation == keys.end() || orientation->second == "rd") &&
                !keys.contains("KTXswizzle"),
            "KTX2: unsupported orientation or swizzle");
    if (const auto expected = keys.find(kPayloadKey); expected != keys.end())
        Require(expected->second ==
                    Authoring::Detail::Sha256(bytes.subspan(std::size_t{kvdOffset} + kvdLength)),
                "KTX2: payload SHA-256 mismatch");
    const bool gpu = profile.storage == StaticStorage::Bc7   ? support.bc7
                     : profile.storage == StaticStorage::Bc5 ? support.bc5
                     : profile.storage == StaticStorage::Bc4 ? support.bc4
                                                             : support.bc6h;
    Rendering::StaticTexture texture;
    texture.encoding =
        Srgb(kind) ? Rendering::StaticEncoding::Srgb : Rendering::StaticEncoding::Linear;
    texture.storage = gpu                    ? profile.storage
                      : kind == MapKind::Hdr ? StaticStorage::Rgba16f
                                             : StaticStorage::Rgba8;
    const auto blocks = [](std::uint32_t n) {
        return (n + 3) / 4;
    };
    for (std::uint32_t i = 0; i < header.m_level_count; ++i) {
        const auto level = Read<basist::ktx2_level_index>(
            bytes, sizeof(basist::ktx2_header) + i * sizeof(basist::ktx2_level_index));
        const auto source = bytes.subspan(Narrow(level.m_byte_offset), Narrow(level.m_byte_length));
        auto& mip = texture.mips.emplace_back();
        mip.width = std::max(1u, header.m_pixel_width >> i);
        mip.height = std::max(1u, header.m_pixel_height >> i);
        const std::size_t size =
            std::size_t{profile.block} * blocks(mip.width) * blocks(mip.height);
        Require(ZSTD_getFrameContentSize(source.data(), source.size()) == size &&
                    ZSTD_findFrameCompressedSize(source.data(), source.size()) == source.size(),
                "KTX2: invalid Zstd level");
        std::vector<std::uint8_t> data(size);
        Require(ZSTD_decompress(data.data(), size, source.data(), source.size()) == size,
                "KTX2: corrupt Zstd level");
        mip.rgba8 = gpu ? std::move(data) : Decode(data, mip.width, mip.height, kind);
    }
    return texture;
}
} // namespace

std::array<std::uint8_t, 4> LastTexel(const Rendering::StaticTexture& texture) {
    const bool blocks = texture.storage == StaticStorage::Bc7;
    Require(!texture.mips.empty() && (blocks || texture.storage == StaticStorage::Rgba8) &&
                texture.mips.back().rgba8.size() >= (blocks ? 16u : 4u),
            "KTX2: no texel to read");
    const auto* bytes = texture.mips.back().rgba8.data();
    if (!blocks)
        return {bytes[0], bytes[1], bytes[2], bytes[3]};
    std::array<basisu::color_rgba, 16> texels{};
    Require(basisu::unpack_bc7(bytes, texels.data()), "KTX2: corrupt BC7 block");
    return {texels[0].r, texels[0].g, texels[0].b, texels[0].a};
}

std::string_view Name(MapKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    Require(index < kNames.size(), "KTX2: invalid map kind");
    return kNames[index];
}

MapKind KindNamed(std::string_view name) {
    const auto it = std::find(kNames.begin(), kNames.end(), name);
    Require(it != kNames.end(), "KTX2: invalid map kind");
    return static_cast<MapKind>(it - kNames.begin());
}

std::uint32_t DirectFormat(MapKind kind) {
    return DirectProfile(kind).vk;
}

std::vector<std::uint8_t> DirectDescriptor(MapKind kind) {
    const auto profile = DirectProfile(kind);
    const bool hdr = kind == MapKind::Hdr;
    const std::uint32_t samples = kind == MapKind::Normal ? 2 : 1, size = 24 + 16 * samples;
    std::vector<std::uint8_t> result;
    const auto put = [&](std::uint32_t value, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i)
            result.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    put(4 + size, 4);
    put(0, 4); // Khronos vendor, basic descriptor type.
    put(2, 2);
    put(size, 2);
    put(profile.model, 1);
    put(Srgb(kind) || hdr ? 1 : 0, 1); // BT.709 for colour; data maps have none.
    put(Srgb(kind) ? 2 : 1, 1);        // sRGB or linear transfer.
    put(0, 1);                         // Straight alpha.
    put(3, 1);                         // 4x4 texel blocks.
    put(3, 1);
    put(0, 2);
    put(profile.block, 1);
    put(0, 4);
    put(0, 3);
    for (std::uint32_t sample = 0; sample < samples; ++sample) {
        put(sample * profile.block * 8 / samples, 2);
        put(profile.block * 8 / samples - 1, 1);
        put(sample | (hdr ? 0x80 : 0), 1); // Channel, float qualifier for BC6H.
        put(0, 4);
        put(hdr ? 0xBF800000 : 0, 4);
        put(hdr ? 0x7F800000 : 0xFFFFFFFF, 4);
    }
    return result;
}

Rendering::StaticTexture
Transcode(std::span<const std::uint8_t> bytes, MapKind kind, TextureSupport support) {
    if (Read<basist::ktx2_header>(bytes, 0).m_vk_format != 0)
        return TranscodeDirect(bytes, kind, support);
    Require(kind != MapKind::Mask && kind != MapKind::Hdr,
            "KTX2: Basis payload does not match map kind");
    CheckContainer(bytes, 0, 16);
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
                  TextureSupport support,
                  TextureOpener open,
                  bool color_only) {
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
        auto stream = open ? open(path) : std::make_unique<std::ifstream>(path, std::ios::binary);
        Require(stream != nullptr, "KTX2: missing sidecar");
        auto& input = *stream;
        input.seekg(0, std::ios::end);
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
        if (color_only && !Srgb(kinds[slot]))
            continue;
        auto& target = result[slot];
        Require(!target.texture, "KTX2: duplicate map binding");
        const auto map = binding.at("map").get<std::size_t>();
        const auto& row = index.at("maps").at(map);
        const auto kind = KindNamed(row.at("kind").get<std::string>());
        Require(kind == kinds[slot] || (kind == MapKind::Mask && name == "occlusionTexture") ||
                    (kind == MapKind::Hdr && name == "emissiveTexture"),
                "KTX2: map kind does not match binding role");
        auto& texture = loaded[{map, kind}];
        if (!texture) {
            const auto suffix = "." + std::to_string(map) + ".ktx2";
            const auto bytes = read(suffix, 512u * 1024 * 1024);
            Require(row.at("suffix") == suffix && row.at("ktx2_bytes") == bytes.size() &&
                        row.at("sha256") == Authoring::Detail::Sha256(bytes),
                    "KTX2: invalid sidecar size, name or SHA-256");
            auto value = Transcode(bytes, kind, support);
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
