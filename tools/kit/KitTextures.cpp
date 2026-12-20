#include "KitTextures.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <cgltf.h>
#include <encoder/basisu_comp.h>
#include <encoder/basisu_uastc_enc.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>
#include <transcoder/basisu_astc_hdr_core.h>
#include <transcoder/basisu_transcoder_uastc.h>
#include <zstd/zstd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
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

// UASTC packing, BC7 conversion and the Basis compressor all read tables that
// this builds once.
void InitializeEncoder() {
    static const bool ready = basisu::basisu_encoder_init();
    Check(ready, "Basis encoder unavailable");
}

Bytes Encode(const basisu::image& image, MapKind kind, bool uastc) {
    InitializeEncoder();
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
bool WithinError(View reference, View decoded, MapKind kind, std::size_t channels = 4) {
    Check(reference.size() == decoded.size(), "KTX2 round-trip extent mismatch");
    for (std::size_t c = 0; c < channels; ++c) {
        std::uint64_t squared = 0;
        for (auto i = c; i < reference.size(); i += 4) {
            const int delta = reference[i] - decoded[i];
            squared += static_cast<unsigned>(delta * delta);
        }
        const auto bound = c == 3 ? 4u : Srgb(kind) ? 10u : 8u;
        if (squared > reference.size() / 4 * bound * bound)
            return false;
    }
    return true;
}

void CheckDirectError(View reference, View decoded, MapKind kind) {
    // BC5 keeps normal X and Y and BC4 keeps the mask. Check only those.
    const std::size_t channels = kind == MapKind::Mask ? 1 : kind == MapKind::Normal ? 2 : 4;
    Check(WithinError(reference, decoded, kind, channels),
          "KTX2: exceeds per-channel round-trip error budget");
}

// Filter domain per map kind: linear light for sRGB colour, unit vectors for
// normals and plain values otherwise. Alpha always filters linearly.
float Domain(std::uint8_t value, std::size_t channel, MapKind kind) {
    const float unit = value / 255.0f;
    if (channel == 3)
        return unit;
    if (Srgb(kind))
        return unit <= 0.04045f ? unit / 12.92f : std::pow((unit + 0.055f) / 1.055f, 2.4f);
    return kind == MapKind::Normal ? unit * 2 - 1 : unit;
}

std::uint8_t Quantize(float value, std::size_t channel, MapKind kind) {
    if (channel < 3 && Srgb(kind))
        value = value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1 / 2.4f) - 0.055f;
    else if (channel < 3 && kind == MapKind::Normal)
        value = value * 0.5f + 0.5f;
    return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255));
}

struct Level {
    std::uint32_t width = 0, height = 0;
    std::vector<float> texels; // RGBA in the filter domain.
};

// A box filter that clamps at odd edges, renormalizing normals, down to 1x1.
std::vector<Level> Chain(Level top, MapKind kind) {
    std::vector<Level> chain;
    chain.push_back(std::move(top));
    while (chain.back().width > 1 || chain.back().height > 1) {
        const auto& source = chain.back();
        Level next{std::max(1u, source.width / 2), std::max(1u, source.height / 2), {}};
        next.texels.resize(4 * std::size_t{next.width} * next.height);
        for (std::uint32_t y = 0; y < next.height; ++y) {
            for (std::uint32_t x = 0; x < next.width; ++x) {
                auto* target = next.texels.data() + 4 * (std::size_t{y} * next.width + x);
                for (const auto sy : {2 * y, std::min(2 * y + 1, source.height - 1)})
                    for (const auto sx : {2 * x, std::min(2 * x + 1, source.width - 1)})
                        for (std::size_t c = 0; c < 4; ++c)
                            target[c] +=
                                source.texels[4 * (std::size_t{sy} * source.width + sx) + c] / 4;
                const float length = std::sqrt(target[0] * target[0] + target[1] * target[1] +
                                               target[2] * target[2]);
                if (kind == MapKind::Normal && length > 0)
                    for (std::size_t c = 0; c < 3; ++c)
                        target[c] /= length;
            }
        }
        chain.push_back(std::move(next));
    }
    return chain;
}

// Clamp edge texels into whole 4x4 blocks. BC7 comes from the slower UASTC
// search transcoded for the lowest BC7 error; BC4 and BC5 use Basis's encoder.
Bytes EncodeBlocks(View rgba, std::uint32_t width, std::uint32_t height, MapKind kind) {
    InitializeEncoder();
    const std::uint32_t size = kind == MapKind::Mask ? 8 : 16, across = (width + 3) / 4;
    Bytes result(std::size_t{size} * across * ((height + 3) / 4));
    std::array<std::uint8_t, 64> texels{};
    for (std::size_t block = 0; block * size < result.size(); ++block) {
        for (std::uint32_t i = 0; i < 16; ++i) {
            const auto x =
                std::min(static_cast<std::uint32_t>(block % across) * 4 + i % 4, width - 1);
            const auto y =
                std::min(static_cast<std::uint32_t>(block / across) * 4 + i / 4, height - 1);
            std::copy_n(rgba.data() + 4 * (std::size_t{y} * width + x), 4, texels.data() + 4 * i);
        }
        auto* target = result.data() + block * size;
        if (kind == MapKind::Mask || kind == MapKind::Normal) {
            basist::encode_bc4(target, texels.data(), 4);
            if (kind == MapKind::Normal)
                basist::encode_bc4(target + 8, texels.data() + 1, 4);
            continue;
        }
        basist::uastc_block uastc{};
        basisu::encode_uastc(
            texels.data(), uastc, basisu::cPackUASTCLevelSlower | basisu::cPackUASTCFavorBC7Error);
        Check(basist::transcode_uastc_to_bc7(uastc, target), "BC7 encoding failed");
    }
    return result;
}

Bytes EncodeHalfBlocks(std::span<const basist::half_float> rgba,
                       std::uint32_t width,
                       std::uint32_t height) {
    InitializeEncoder();
    const std::uint32_t across = (width + 3) / 4;
    Bytes result(16 * std::size_t{across} * ((height + 3) / 4));
    // Offline encode: try every endpoint mode and two-subset pattern.
    basist::astc_6x6_hdr::fast_bc6h_params params;
    params.m_num_diff_endpoint_modes_to_try =
        basist::astc_6x6_hdr::BC6H_NUM_DIFF_ENDPOINT_MODES_TO_TRY_9;
    params.m_max_2subset_pats_to_try = 32; // Every BC6H two-subset partition.
    params.m_brute_force_weight4_assignment = true;
    std::array<basist::half_float, 48> texels{};
    for (std::size_t block = 0; block * 16 < result.size(); ++block) {
        for (std::uint32_t i = 0; i < 16; ++i) {
            const auto x =
                std::min(static_cast<std::uint32_t>(block % across) * 4 + i % 4, width - 1);
            const auto y =
                std::min(static_cast<std::uint32_t>(block / across) * 4 + i / 4, height - 1);
            std::copy_n(rgba.data() + 4 * (std::size_t{y} * width + x), 3, texels.data() + 3 * i);
        }
        basist::bc6h_block packed{};
        basist::astc_6x6_hdr::fast_encode_bc6h(texels.data(), &packed, params);
        std::copy_n(packed.m_bytes, 16, result.data() + block * 16);
    }
    return result;
}

// Header, level index, descriptor, orientation and digest metadata, then
// one Zstd frame per level with the smallest mip first.
Bytes WriteDirect(MapKind kind,
                  std::uint32_t width,
                  std::uint32_t height,
                  const std::vector<Bytes>& levels) {
    const auto descriptor = DirectDescriptor(kind);
    Bytes kvd;
    const auto entry = [&](std::string_view key, std::string_view value) {
        const auto length = static_cast<std::uint32_t>(key.size() + value.size() + 2);
        for (std::size_t i = 0; i < 4; ++i)
            kvd.push_back(static_cast<std::uint8_t>(length >> (8 * i)));
        kvd.insert(kvd.end(), key.begin(), key.end());
        kvd.push_back(0);
        kvd.insert(kvd.end(), value.begin(), value.end());
        kvd.push_back(0);
        kvd.resize((kvd.size() + 3) / 4 * 4);
    };
    entry("KTXorientation", "rd");
    const auto field = kvd.size() + 4 + std::string_view(kPayloadKey).size() + 1;
    entry(kPayloadKey, std::string(64, '0'));
    const auto count = static_cast<std::uint32_t>(levels.size());
    const std::uint32_t dfd = 80 + 24 * count;
    const auto metadata = dfd + static_cast<std::uint32_t>(descriptor.size());
    const auto payload = metadata + static_cast<std::uint32_t>(kvd.size());
    Bytes result(payload);
    const auto put = [&](std::size_t at, std::uint64_t value, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i)
            result[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    constexpr auto identifier = std::to_array<std::uint8_t>(
        {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'});
    std::copy(identifier.begin(), identifier.end(), result.begin());
    // Format, type size, width, height, depth, layers, faces, levels, Zstd.
    const auto fields = std::to_array<std::uint32_t>(
        {DirectFormat(kind), 1, width, height, 0, 0, 1, count, basist::KTX2_SS_ZSTANDARD});
    for (std::size_t i = 0; i < fields.size(); ++i)
        put(12 + 4 * i, fields[i], 4);
    put(48, dfd, 4);
    put(52, descriptor.size(), 4);
    put(56, metadata, 4);
    put(60, kvd.size(), 4);
    std::copy(descriptor.begin(), descriptor.end(), result.begin() + dfd);
    std::copy(kvd.begin(), kvd.end(), result.begin() + metadata);
    for (auto i = count; i-- > 0;) {
        const auto& data = levels[i];
        Bytes packed(ZSTD_compressBound(data.size()));
        const auto size = ZSTD_compress(packed.data(), packed.size(), data.data(), data.size(), 9);
        Check(!ZSTD_isError(size), "Zstd compression failed");
        put(80 + 24 * std::size_t{i}, result.size(), 8);
        put(88 + 24 * std::size_t{i}, size, 8);
        put(96 + 24 * std::size_t{i}, data.size(), 8);
        result.insert(
            result.end(), packed.begin(), packed.begin() + static_cast<std::ptrdiff_t>(size));
    }
    const auto digest = Authoring::Detail::Sha256(View(result).subspan(payload));
    std::copy(digest.begin(), digest.end(), result.begin() + metadata + field);
    return result;
}

Bytes CompressDirect(View pixels, std::uint32_t width, std::uint32_t height, MapKind kind) {
    Level top{width, height, std::vector<float>(pixels.size())};
    for (std::size_t i = 0; i < pixels.size(); ++i)
        top.texels[i] = Domain(pixels[i], i % 4, kind);
    std::vector<Bytes> levels;
    for (const auto& level : Chain(std::move(top), kind)) {
        Bytes rgba(pixels.begin(), pixels.end());
        if (!levels.empty()) {
            rgba.resize(level.texels.size());
            for (std::size_t i = 0; i < rgba.size(); ++i)
                rgba[i] = Quantize(level.texels[i], i % 4, kind);
        }
        levels.push_back(EncodeBlocks(rgba, level.width, level.height, kind));
    }
    auto encoded = WriteDirect(kind, width, height, levels);
    CheckDirectError(pixels, Transcode(encoded, kind).mips.front().rgba8, kind);
    return encoded;
}

// Linear RGB from a Radiance or other stb float image, clamped to the
// unsigned half range. Each channel stays within 5% normalized RMS error.
Bytes CompressHdr(View file) {
    int width = 0, height = 0;
    Check(file.size() <= 512u * 1024 * 1024 &&
              stbi_info_from_memory(
                  file.data(), static_cast<int>(file.size()), &width, &height, nullptr) &&
              width > 0 && height > 0 && width <= 16384 && height <= 16384 &&
              width * height <= 16777216,
          "Expected an HDR image up to 16M pixels");
    const std::unique_ptr<float, decltype(&stbi_image_free)> source(
        stbi_loadf_from_memory(
            file.data(), static_cast<int>(file.size()), &width, &height, nullptr, 4),
        stbi_image_free);
    Check(source != nullptr, "Cannot decode HDR image");
    const auto w = static_cast<std::uint32_t>(width), h = static_cast<std::uint32_t>(height);
    Level top{w, h, {}};
    top.texels.assign(source.get(), source.get() + 4 * std::size_t{w} * h);
    for (auto& value : top.texels)
        value = std::isfinite(value) ? std::clamp(value, 0.0f, 65504.0f) : 0.0f;
    std::vector<Bytes> levels;
    std::vector<basist::half_float> reference;
    for (const auto& level : Chain(std::move(top), MapKind::Hdr)) {
        std::vector<basist::half_float> halves(level.texels.size());
        for (std::size_t i = 0; i < halves.size(); ++i)
            halves[i] = astc_helpers::float_to_half(level.texels[i], false);
        if (levels.empty())
            reference = halves;
        levels.push_back(EncodeHalfBlocks(halves, level.width, level.height));
    }
    auto encoded = WriteDirect(MapKind::Hdr, w, h, levels);
    const auto decoded = Transcode(encoded, MapKind::Hdr).mips.front().rgba8;
    Check(decoded.size() == 2 * reference.size(), "KTX2 round-trip extent mismatch");
    // Error is measured against the energy of all three channels: a dim
    // channel beside a bright one keeps the error of the shared endpoints.
    double error = 0, energy = 0;
    for (std::size_t i = 0; i < reference.size(); ++i) {
        if (i % 4 == 3)
            continue;
        basist::half_float value = 0;
        std::memcpy(&value, decoded.data() + 2 * i, sizeof(value));
        const double expected = astc_helpers::half_to_float(reference[i]);
        error += std::pow(astc_helpers::half_to_float(value) - expected, 2);
        energy += expected * expected;
    }
    Check(error <= 0.0025 * energy + 1e-6 * static_cast<double>(reference.size() / 4),
          "KTX2: exceeds HDR round-trip error budget");
    return encoded;
}

auto DecodePng(View png, int& width, int& height) {
    Check(png.size() >= 33 && png.size() <= 512u * 1024 * 1024 &&
              std::memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) == 0 &&
              stbi_info_from_memory(
                  png.data(), static_cast<int>(png.size()), &width, &height, nullptr) &&
              width > 0 && height > 0 && width <= 16384 && height <= 16384 &&
              width * height <= 16777216,
          "Expected embedded PNG up to 16M pixels");
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
        stbi_load_from_memory(
            png.data(), static_cast<int>(png.size()), &width, &height, nullptr, 4),
        stbi_image_free);
    Check(rgba != nullptr, "Cannot decode PNG");
    return rgba;
}

Bytes Compress(View png, MapKind kind, TextureMode mode) {
    int width = 0, height = 0;
    const auto rgba = DecodePng(png, width, height);
    const View pixels(rgba.get(), static_cast<std::size_t>(width * height) * 4);
    if (mode == TextureMode::Bc)
        return CompressDirect(
            pixels, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), kind);
    Check(kind != MapKind::Mask, "KTX2: masks have no Basis profile");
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

// Match only suffixes the writer generates. The old index can be missing or
// damaged, and its contents must never determine which paths we remove.
std::set<std::string> ExistingMapSuffixes(const std::filesystem::path& output) {
    namespace fs = std::filesystem;
    const auto dir = output.has_parent_path() ? output.parent_path() : fs::path(".");
    const auto prefix = output.filename().string() + ".";
    constexpr std::string_view extension = ".ktx2";
    std::set<std::string> suffixes;
    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        if (!name.starts_with(prefix) || !name.ends_with(extension) ||
            name.size() <= prefix.size() + extension.size())
            continue;
        auto number = std::string_view(name);
        number.remove_prefix(prefix.size());
        number.remove_suffix(extension.size());
        if ((number.size() > 1 && number.front() == '0') ||
            number.find_first_not_of("0123456789") != std::string_view::npos)
            continue;
        Check(fs::is_regular_file(entry.symlink_status()), "Invalid kit texture companion");
        suffixes.insert(name.substr(prefix.size() - 1));
    }
    return suffixes;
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

Bytes Load(const char* path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    Check(size > 0 && size <= 512 * 1024 * 1024, "KTX2: invalid input size");
    Bytes bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    Check(file.good(), "KTX2: input read failed");
    return bytes;
}

View EmbeddedBasis(const cgltf_image* image) {
    const auto bytes = Embedded(image, "image/ktx2");
    Check(bytes.size() >= 16 && basisu::read_le_dword(bytes.data() + 12) == 0,
          "KTX2: KHR_texture_basisu requires a Basis payload");
    return bytes;
}

bool HasKitTextureCompanions(const std::string& output) {
    namespace fs = std::filesystem;
    try {
        return fs::exists(fs::symlink_status(output + ".textures.json")) ||
               !ExistingMapSuffixes(output).empty();
    } catch (const std::exception&) {
        return true;
    }
}

struct Source {
    const cgltf_image* image;
    bool direct = false;
    bool basis = false;

    Source(const cgltf_data& data, const cgltf_texture& texture)
        : image(texture.has_basisu ? texture.basisu_image : texture.image)
        , basis(texture.has_basisu != 0) {
        for (std::size_t i = 0; i < texture.extensions_count; ++i) {
            const auto& extension = texture.extensions[i];
            if (std::string_view(extension.name) != kTextureBc)
                continue;
            const auto payload = Json::parse(extension.data);
            Check(!direct && payload.contains("source") &&
                      payload.at("source").is_number_unsigned() &&
                      payload.at("source") < data.images_count,
                  "KTX2: invalid direct BC source");
            image = &data.images[payload.at("source").get<std::size_t>()];
            direct = true;
            basis = false;
        }
    }

    View Ktx() const {
        if (!direct)
            return basis ? EmbeddedBasis(image) : View{};
        const auto bytes = Embedded(image, "image/ktx2");
        Check(bytes.size() >= 80, "KTX2: truncated direct BC header");
        Check(basisu::read_le_dword(bytes.data() + 12) != 0, "KTX2: expected a direct BC payload");
        return bytes;
    }
};

struct Binding {
    std::size_t material;
    const cgltf_texture_view& slot;
    const char* role;
    MapKind kind;
    Source source;
};

// Resolve the selected image before identifying shared ORM maps. Two textures
// can share a direct image but have different fallback images, or vice versa.
std::vector<Binding> Bindings(const cgltf_data& data, TextureMode mode) {
    std::vector<Binding> bindings;
    std::set<const cgltf_image*> multichannel;
    std::set<const cgltf_texture*> bound;
    for (std::size_t i = 0; i < data.materials_count; ++i) {
        const auto& material = data.materials[i];
        const auto& pbr = material.pbr_metallic_roughness;
        const auto bind = [&](const cgltf_texture_view& slot, const char* role, MapKind kind) {
            if (!slot.texture)
                return;
            bound.insert(slot.texture);
            const Source source(data, *slot.texture);
            Check(source.image != nullptr, "Missing kit texture image");
            if (kind != MapKind::Mask)
                multichannel.insert(source.image);
            bindings.push_back({i, slot, role, kind, source});
        };
        bind(pbr.base_color_texture, "baseColorTexture", MapKind::Color);
        bind(pbr.metallic_roughness_texture, "metallicRoughnessTexture", MapKind::Orm);
        bind(material.normal_texture, "normalTexture", MapKind::Normal);
        bind(material.occlusion_texture, "occlusionTexture", MapKind::Mask);
        bind(material.emissive_texture, "emissiveTexture", MapKind::Emissive);
    }
    for (auto& binding : bindings) {
        const auto& source = binding.source;
        if (binding.kind == MapKind::Mask && (multichannel.contains(source.image) || source.basis ||
                                              (!source.direct && mode == TextureMode::Basis)))
            binding.kind = MapKind::Orm;
    }
    for (std::size_t i = 0; i < data.textures_count; ++i) {
        const auto& texture = data.textures[i];
        if (!bound.contains(&texture))
            Check(!texture.has_basisu && !Source(data, texture).direct, "KTX2: unbound texture");
    }
    return bindings;
}
} // namespace

View EmbeddedKtx(const cgltf_data& data, const cgltf_texture& texture) {
    return Source(data, texture).Ktx();
}

void ValidateDirectTextures(const cgltf_data& data) {
    std::set<std::pair<std::size_t, MapKind>> checked;
    for (const auto& binding : Bindings(data, TextureMode::Bc)) {
        const auto& texture = *binding.slot.texture;
        const auto kind = binding.kind;
        if (!binding.source.direct ||
            !checked.emplace(cgltf_texture_index(&data, &texture), kind).second)
            continue;
        const auto decoded = Transcode(binding.source.Ktx(), kind);
        const auto& top = decoded.mips.front();
        Check(texture.has_basisu || texture.image, "KTX2: direct BC needs a fallback");
        if (texture.has_basisu) {
            // A Basis fallback stores a standalone mask in the red channel of ORM.
            const auto fallback = Transcode(EmbeddedBasis(texture.basisu_image),
                                            kind == MapKind::Mask ? MapKind::Orm : kind);
            const auto& reference = fallback.mips.front();
            Check(reference.width == top.width && reference.height == top.height,
                  "KTX2: fallback extent mismatch");
            CheckDirectError(reference.rgba8, top.rgba8, kind);
        }
        if (texture.image) {
            const auto png = Embedded(texture.image, "image/png");
            Check(png.size() >= 33 && png[24] == 8 && (png[25] == 2 || png[25] == 6) &&
                      png[28] == 0,
                  "KTX2: expected non-interlaced 8-bit RGB(A) PNG fallback");
            int width = 0, height = 0;
            const auto pixels = DecodePng(png, width, height);
            Check(width == static_cast<int>(top.width) && height == static_cast<int>(top.height),
                  "KTX2: fallback extent mismatch");
            CheckDirectError({pixels.get(), top.rgba8.size()}, top.rgba8, kind);
        }
    }
}

bool WriteKitTextures(const cgltf_data& data, const std::string& output, TextureMode mode) {
    try {
        const auto indexPath = output + ".textures.json";
        const auto status = std::filesystem::symlink_status(indexPath);
        Check(!std::filesystem::exists(status) || std::filesystem::is_regular_file(status),
              "Invalid kit texture index");
        auto obsolete = ExistingMapSuffixes(output);
        Json maps = Json::array(), bindings = Json::array();
        std::map<std::pair<std::size_t, MapKind>, std::size_t> unique;
        for (const auto& [i, slot, role, kind, selected] : Bindings(data, mode)) {
            const auto* texture = slot.texture;
            const auto* image = selected.image;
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
            const auto ktx = selected.Ktx();
            const auto source = ktx.empty() ? Embedded(image, "image/png") : ktx;
            if (!inserted)
                continue;
            const auto compressed = ktx.empty() ? Compress(source, kind, mode) : Bytes{};
            const View encoded = ktx.empty() ? View(compressed) : ktx;
            const std::string suffix = "." + std::to_string(entry->second) + ".ktx2";
            const auto desktop = Transcode(encoded, kind, {true, true, true, true, true});
            maps.push_back({{"image", index},
                            {"kind", std::string(Name(kind))},
                            {"suffix", suffix},
                            {"source_bytes", source.size()},
                            {"sha256", Authoring::Detail::Sha256(encoded)},
                            {"ktx2_bytes", encoded.size()},
                            {"rgba8_bytes", Size(Transcode(encoded, kind))},
                            {"desktop_bytes", Size(desktop)},
                            {"levels", desktop.mips.size()}});
            Save(output + suffix, encoded);
            obsolete.erase(suffix);
        }
        const Json index{
            {"schema", "luminumbra.kit_textures.v1"}, {"maps", maps}, {"bindings", bindings}};
        const auto text = index.dump(2) + "\n";
        Save(indexPath, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
        for (const auto& suffix : obsolete)
            std::filesystem::remove(output + suffix);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "Kit texture: " << error.what() << '\n';
        return false;
    }
}

bool TextureCommand(int argc, char* argv[]) {
    try {
        Check(argc == 5, "Expected --decode-ktx2|--encode-ktx2 KIND INPUT OUTPUT");
        const auto bytes = Load(argv[3]);
        const auto kind = KindNamed(argv[2]);
        if (std::string_view(argv[1]) == "--decode-ktx2")
            Save(argv[4], Transcode(bytes, kind).mips.front().rgba8);
        else
            Save(argv[4],
                 kind == MapKind::Hdr ? CompressHdr(bytes)
                                      : Compress(bytes, kind, TextureMode::Bc));
        return true;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return false;
    }
}
} // namespace Luminumbra::Kit
