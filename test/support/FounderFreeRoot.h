#pragma once

// Test-support code only: never include from src/.

#include "UniqueTempPath.h"

#include <filesystem>
#include <string>
#include <system_error>

namespace Luminumbra::TestSupport {

// The shipped simulation data without the founder list, for tests whose animals and
// plants are exactly the ones they place. A world with founders also creates its own
// animals, and those take persistent ids.
class FounderFreeRoot {
public:
    explicit FounderFreeRoot(const std::filesystem::path& source_root)
        : m_root(CreateUniqueTempDirectory("luminumbra_founder_free_root_")) {
        namespace fs = std::filesystem;
        fs::create_directories(m_root / "data");
        fs::create_directories(m_root / "worlds/atlas");
        fs::copy(source_root / "data/common", m_root / "data/common", fs::copy_options::recursive);
        fs::copy(source_root / "worlds/atlas/presets",
                 m_root / "worlds/atlas/presets",
                 fs::copy_options::recursive);
        fs::remove(m_root / "data/common/sim/distant_policy.json");
    }
    FounderFreeRoot(const FounderFreeRoot&) = delete;
    FounderFreeRoot& operator=(const FounderFreeRoot&) = delete;
    ~FounderFreeRoot() {
        std::error_code ignored;
        std::filesystem::remove_all(m_root, ignored);
    }

    // GameSession::SetRootPath expects a trailing separator.
    [[nodiscard]] std::string String() const {
        return m_root.generic_string() + '/';
    }

private:
    std::filesystem::path m_root;
};

} // namespace Luminumbra::TestSupport
