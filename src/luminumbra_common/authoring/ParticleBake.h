#pragma once

#include "ParticleSystemData.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Authoring {

inline constexpr std::size_t kMaxParticleBakeBytes = 8 * 1024 * 1024;

[[nodiscard]] std::vector<std::uint8_t> BakeParticleSystem(const ParticleSystemData& system);

// Keep the bake beside its source. Loading verifies references relative to file, including
// their digests, and returns the same admitted data as ParseParticleSystem.
[[nodiscard]] ParticleResult LoadParticleBake(std::span<const std::uint8_t> bytes,
                                              const std::filesystem::path& file,
                                              std::string_view expected_source_digest = {});

[[nodiscard]] ParticleResult ReadParticleBake(const std::filesystem::path& file,
                                              std::string_view expected_source_digest = {});

namespace Detail {
// One read session pins the same content directory for the document and all references.
class ParticleDirectory;
class ParticleReader {
public:
    explicit ParticleReader(const std::filesystem::path& file);
    ~ParticleReader();
    ParticleResult read(ParticleChecksums checksums, bool binary, std::string_view expected = {});
    ParticleResult
    parse(std::string_view source, ParticleChecksums checksums, bool embedded = false);
    ParticleResult load(std::span<const std::uint8_t> bytes, std::string_view expected);

private:
    std::filesystem::path file_;
    std::unique_ptr<ParticleDirectory> directory_;
};
} // namespace Detail

} // namespace Luminumbra::Authoring
