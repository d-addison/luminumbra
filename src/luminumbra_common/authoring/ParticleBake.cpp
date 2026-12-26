#include "ParticleBake.h"

#include "../core/FilesystemPath.h"
#include "PrefabDigest.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace Luminumbra::Authoring {
namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr std::string_view kMagic = "LFXB";
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kDigestOffset = 8;
constexpr std::size_t kDirectory = kDigestOffset + 64;
constexpr std::size_t kOffsets = 5;
constexpr std::size_t kHeader = kDirectory + kOffsets * 4;
// 32 emitters of 32 rows, 16 asset records, and at most four binary bytes per
// canonical source byte for the densest legal sequence of curve keys.
constexpr std::size_t kMaxModules = 128 * 1024;
constexpr std::size_t kMaxCurves = 4 * 1024 * 1024;
constexpr std::size_t kMaxAssets = 8 * 1024;

std::uint32_t Narrow(std::size_t value) {
    if (value > std::numeric_limits<std::uint32_t>::max())
        throw std::length_error("particle section exceeds offset range");
    return static_cast<std::uint32_t>(value);
}

void Word(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

void Number(Bytes& bytes, double value) {
    const auto bits = std::bit_cast<std::uint64_t>(value);
    Word(bytes, static_cast<std::uint32_t>(bits));
    Word(bytes, static_cast<std::uint32_t>(bits >> 32));
}

void String(Bytes& bytes, const std::string& value) {
    Word(bytes, Narrow(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
}

std::uint32_t ReadWord(std::span<const std::uint8_t> header, std::size_t at) {
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i)
        result |= static_cast<std::uint32_t>(header[at + i]) << (8 * i);
    return result;
}

void WriteCurve(Bytes& output, const ParticleCurve& curve) {
    String(output, curve.field);
    Word(output, curve.components);
    Word(output, Narrow(curve.keys.size()));
    // The control points are the exact samples of a piecewise linear function.
    for (const auto& key : curve.keys) {
        Number(output, key.age);
        for (std::size_t i = 0; i < curve.components; ++i)
            Number(output, key.value.at(i));
    }
}

Bytes Assets(const nlohmann::json& source) {
    Bytes result;
    const auto& textures = source.at("textures");
    Word(result, Narrow(textures.size()));
    for (const auto& texture : textures) {
        for (const auto key : {"id", "path", "sha256", "channels"})
            String(result, texture.at(key).get_ref<const std::string&>());
        for (const auto& size : texture.at("size"))
            Word(result, size.get<std::uint32_t>());
        Word(result, texture.at("layers").get<std::uint32_t>());
    }
    return result;
}

} // namespace

std::string ParticleSystemData::sourceDigest() const {
    const auto& source = bakeSource();
    return Detail::Sha256({reinterpret_cast<const std::uint8_t*>(source.data()), source.size()});
}

std::vector<std::uint8_t> BakeParticleSystem(const ParticleSystemData& system) {
    const auto& source = system.bakeSource();
    const auto digest = system.sourceDigest();
    if (digest.size() != kDirectory - kDigestOffset)
        throw std::logic_error("invalid particle digest width");
    Bytes modules;
    Bytes curves;
    Word(modules, Narrow(system.emitters().size()));
    std::uint32_t first_curve = 0;
    for (const auto& emitter : system.emitters()) {
        String(modules, emitter.id);
        String(modules, emitter.space);
        Word(modules, emitter.max_particles);
        Word(modules, Narrow(emitter.modules.size()));
        for (const auto& module : emitter.modules) {
            String(modules, module.op);
            String(modules, module.id);
            Word(modules, first_curve);
            Word(modules, Narrow(module.curves.size()));
            for (const auto& curve : module.curves) {
                WriteCurve(curves, curve);
                ++first_curve;
            }
        }
    }
    const auto assets = Assets(system.definition());
    if (modules.size() > kMaxModules || curves.size() > kMaxCurves || assets.size() > kMaxAssets)
        throw std::length_error("particle table exceeds byte budget");
    Bytes bytes(kMagic.begin(), kMagic.end());
    Word(bytes, kVersion);
    bytes.insert(bytes.end(), digest.begin(), digest.end());
    std::size_t offset = kHeader;
    Word(bytes, Narrow(offset));
    for (const auto size : {source.size(), modules.size(), curves.size(), assets.size()}) {
        offset += size;
        Word(bytes, Narrow(offset));
    }
    bytes.reserve(offset);
    bytes.insert(bytes.end(), source.begin(), source.end());
    for (const auto* table : std::array<const Bytes*, 3>{&modules, &curves, &assets})
        bytes.insert(bytes.end(), table->begin(), table->end());
    return bytes;
}

ParticleResult LoadParticleBake(std::span<const std::uint8_t> bytes,
                                const std::filesystem::path& file,
                                std::string_view expected_source_digest) {
    return Detail::ParticleReader(file).load(bytes, expected_source_digest);
}

ParticleResult ReadParticleBake(const std::filesystem::path& file,
                                std::string_view expected_source_digest) {
    return Detail::ParticleReader(file).read(
        ParticleChecksums::Verify, true, expected_source_digest);
}

ParticleResult Detail::ParticleReader::load(std::span<const std::uint8_t> bytes,
                                            std::string_view expected_source_digest) {
    const auto refuse = [&](const char* code, const char* message, const char* allowed) {
        const auto name = Filesystem::GenericUtf8PathString(file_);
        return ParticleResult{std::nullopt, {{name, code, "", message, allowed}}};
    };
    if (bytes.size() > kMaxParticleBakeBytes)
        return refuse("bake_bounds", "Particle bake too large", "at most 8 MiB");
    if (bytes.size() < kHeader || !std::equal(kMagic.begin(), kMagic.end(), bytes.begin()))
        return refuse("bake_header", "Missing particle header", "LFXB, at least 92 bytes");
    if (ReadWord(bytes, 4) != kVersion)
        return refuse("unsupported_version", "Unsupported particle bake", "1");

    std::array<std::uint32_t, kOffsets> offsets{};
    for (std::size_t i = 0; i < offsets.size(); ++i)
        offsets.at(i) = ReadWord(bytes, kDirectory + 4 * i);
    const auto limit = ParticleSystemSchema().at("x-maxBytes").get<std::size_t>();
    if (offsets.front() != kHeader || offsets.back() != bytes.size() ||
        !std::is_sorted(offsets.begin(), offsets.end()) || offsets.at(1) == offsets.front() ||
        offsets.at(1) - offsets.front() > limit || offsets.at(2) - offsets.at(1) < 4 ||
        offsets.at(2) - offsets.at(1) > kMaxModules || offsets.at(3) - offsets.at(2) > kMaxCurves ||
        offsets.back() - offsets.at(3) < 4 || offsets.back() - offsets.at(3) > kMaxAssets)
        return refuse("bake_bounds", "Invalid offsets", "ordered, bounded, exact file size");

    const auto source = bytes.subspan(offsets.front(), offsets.at(1) - offsets.front());
    const auto digest = Detail::Sha256(source);
    if (!std::equal(digest.begin(),
                    digest.end(),
                    bytes.begin() + kDigestOffset,
                    bytes.begin() + kDirectory))
        return refuse("bake_digest", "Source digest mismatch", "SHA-256 of embedded source");
    if (!expected_source_digest.empty() && digest != expected_source_digest)
        return refuse("stale_bake", "Effect changed since baking", "matching source SHA-256");

    // Never allocate or index from a stored module count, curve range or path length. Rebuild
    // from the bounded source and require every byte (including the directory) to agree.
    auto result = parse({reinterpret_cast<const char*>(source.data()), source.size()},
                        ParticleChecksums::Verify,
                        true);
    if (result.system) {
        const auto expected = BakeParticleSystem(*result.system);
        if (!std::equal(expected.begin(), expected.end(), bytes.begin(), bytes.end()))
            return refuse("bake_tables", "Inconsistent baked data", "canonical source and tables");
    }
    return result;
}

} // namespace Luminumbra::Authoring
