#include "ComponentMember.h"

#include "SavedInputFile.h"

#include <utility>

namespace Luminumbra::Persistence {

bool ReadComponentMember(const std::filesystem::path& save_dir,
                         const std::stop_token& stop,
                         std::vector<ComponentBlock>& blocks,
                         std::string& error) {
    const SavedInputFile input(save_dir / kComponentStatePath);
    if (input.missing()) {
        blocks.clear();
        return true;
    }
    std::string bytes;
    if (!input.read(bytes, ComponentRegistry::kMaxBytes, stop)) {
        error = stop.stop_requested() ? "Saved-world validation cancelled."
                                      : "Corrupt component state: unreadable member.";
        return false;
    }
    std::string detail;
    // A writer never leaves an empty member behind.
    if (bytes.empty())
        detail = "empty member";
    if (!detail.empty() || !DecodeComponentBlocks(bytes, blocks, detail)) {
        error = "Corrupt component state: " + detail;
        return false;
    }
    return true;
}

} // namespace Luminumbra::Persistence
