#include "../persistence/WorldClockAuthority.h"

#include "../persistence/AuthorityContributor.h"
#include "../world/WorldClock.h"

#include <nlohmann/json.hpp>

namespace Luminumbra::Persistence {
namespace {

class WorldClockAuthorityAdapter final : public IAuthorityMetadataContributor {
public:
    explicit WorldClockAuthorityAdapter(world::WorldClock& clock)
        : m_clock(clock)
        , m_bytes(clock.canonical_bytes()) {}

    [[nodiscard]] std::string_view contributor_id() const noexcept override {
        return WorldClockAuthority::kContributorId;
    }
    [[nodiscard]] std::string_view canonical_state() const noexcept override {
        return m_bytes;
    }
    void WriteMetadata(nlohmann::json& metadata) const override {
        m_clock.write_metadata(metadata);
    }
    [[nodiscard]] bool PrepareRestore(const nlohmann::json& metadata, std::string& error) override {
        if (!world::WorldClock::from_metadata(metadata, m_prepared, error)) {
            return false;
        }
        m_preparedBytes = m_prepared.canonical_bytes();
        return true;
    }
    void CommitRestore() noexcept override {
        m_clock = m_prepared;
        m_bytes.swap(m_preparedBytes);
    }

private:
    world::WorldClock& m_clock;
    // Clock records are bounded to a 15-byte tag plus at most 28 payload bytes.
    std::string m_bytes;
    world::WorldClock m_prepared;
    std::string m_preparedBytes;
};

} // namespace

std::unique_ptr<IAuthorityMetadataContributor> MakeWorldClockContributor(world::WorldClock& clock) {
    return std::make_unique<WorldClockAuthorityAdapter>(clock);
}

} // namespace Luminumbra::Persistence
