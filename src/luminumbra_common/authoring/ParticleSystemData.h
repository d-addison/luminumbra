#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Authoring {

inline constexpr std::size_t kParticleDiagnosticLimit = 64;

struct ParticleDiagnostic {
    static constexpr const char* severity = "error";
    std::string file;
    std::string code;
    std::string pointer;
    std::string message;
    std::string allowed;
};

void to_json(nlohmann::json& output, const ParticleDiagnostic& diagnostic);

struct ParticleKey {
    double age;
    std::array<double, 3> value;
};

struct ParticleCurve {
    std::string field;
    std::uint32_t components;
    std::vector<ParticleKey> keys;
    // Empty for age curves. Otherwise sample with the named normalized float input.
    std::string input;

    [[nodiscard]] std::array<double, 3> sample(double age) const;
};

struct ParticleModule {
    std::string op;
    std::string id;
    nlohmann::json fields;
    std::vector<ParticleCurve> curves;
};

struct ParticleEmitter {
    std::string id;
    std::string space;
    std::uint32_t max_particles;
    std::vector<ParticleModule> modules;
};

enum class ParticleChecksums {
    Verify,
    Refresh
};
struct ParticleResult;
using ParticleFileId = std::array<std::uint64_t, 3>;
namespace Detail {
class ParticleReader;
}

// Only the parser constructs a system. The compact bake source excludes editor metadata.
class ParticleSystemData {
public:
    // Consumer view, with schema defaults applied and editor metadata removed.
    [[nodiscard]] const nlohmann::json& definition() const {
        return definition_;
    }
    [[nodiscard]] const std::vector<ParticleEmitter>& emitters() const {
        return emitters_;
    }
    [[nodiscard]] std::string formatted() const;
    [[nodiscard]] const std::string& bakeSource() const {
        return bake_source_;
    }
    [[nodiscard]] std::string sourceDigest() const;

    // Native identities of the source (when read from disk) and external textures.
    // Never serialized. Used to reject output aliases without reopening asset paths.
    [[nodiscard]] const std::vector<ParticleFileId>& inputFiles() const {
        return input_files_;
    }

private:
    friend class Detail::ParticleReader;
    ParticleSystemData(nlohmann::json definition, std::string with_editor, std::string bake_source);
    nlohmann::json definition_;
    std::vector<ParticleEmitter> emitters_;
    std::string with_editor_;
    std::string bake_source_;
    std::vector<ParticleFileId> input_files_;
};

struct ParticleResult {
    std::optional<ParticleSystemData> system;
    std::vector<ParticleDiagnostic> diagnostics;
};

[[nodiscard]] const nlohmann::json& ParticleSystemSchema();

// The parent of file is the content root for all texture references.
[[nodiscard]] ParticleResult
ParseParticleSystem(std::string_view source,
                    const std::filesystem::path& file,
                    ParticleChecksums checksums = ParticleChecksums::Verify);

[[nodiscard]] ParticleResult
ReadParticleSystem(const std::filesystem::path& file,
                   ParticleChecksums checksums = ParticleChecksums::Verify);

} // namespace Luminumbra::Authoring
