#include "HostedSave.h"

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/persistence/PublicationFilesystem.h"
#include "luminumbra_common/persistence/SaveTransaction.h"

#include <algorithm>
#include <cstdint>
#include <system_error>
#include <vector>

namespace Luminumbra::Client {
namespace {
namespace fs = std::filesystem;
namespace files = Persistence::PublicationFilesystem;

constexpr std::string_view kMark = "_copy";
constexpr std::size_t kMaxIdBytes = 128;
constexpr int kMaxCopies = 1000;
constexpr int kMaxDepth = 8;
constexpr std::size_t kMaxFiles = 1u << 20;

constexpr const char* kGone = "That world is not there any more.";
constexpr const char* kUnreadable = "The world has files that cannot be copied safely.";
constexpr const char* kUnwritable =
    "The world could not be copied. Check disk space and permissions.";
constexpr const char* kChanged = "The world was being saved. Try again in a moment.";

struct Entry {
    fs::path path; // relative to the save
    std::uint64_t bytes = 0;
    fs::file_time_type changed;
    bool directory = false;
    bool operator==(const Entry&) const = default;
};

// False when the save holds a link, a special file or more than a world can have.
bool List(const fs::path& save, const fs::path& below, int depth, std::vector<Entry>& out) {
    if (depth > kMaxDepth)
        return false;
    for (const auto& entry : files::DirectoryEntries(save / below)) {
        const auto path = below / entry.path().filename();
        const auto status = files::symlink_status(save / path);
        if (out.size() == kMaxFiles || files::is_symlink(status))
            return false;
        if (files::is_directory(status)) {
            out.push_back({path, 0, {}, true});
            if (!List(save, path, depth + 1, out))
                return false;
        } else if (files::is_regular_file(status)) {
            const auto native = Filesystem::NativeFilePath(save / path);
            out.push_back({path, fs::file_size(native), fs::last_write_time(native), false});
        } else {
            return false;
        }
    }
    return true;
}

bool List(const fs::path& save, std::vector<Entry>& out) {
    if (!List(save, {}, 0, out))
        return false;
    // A directory is always before what it holds.
    std::sort(
        out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
    return true;
}

bool SafeId(const std::string& id) {
    return !id.empty() && id.size() <= kMaxIdBytes && id.front() != '.' &&
           id.find_first_of("/\\:") == std::string::npos;
}

struct Draft {
    fs::path path;
    ~Draft() {
        std::error_code ignored;
        files::remove_all(path, ignored);
    }
};

WorldCopyResult
Copy(const fs::path& save, const std::string& id, const fs::path& to, const std::stop_token& stop) {
    // Keeps this process from publishing a save of this world meanwhile. The two lists find
    // another process.
    const Persistence::detail::SnapshotReadOwnership ownership;
    if (files::is_symlink(save) || !files::is_directory(save) ||
        !files::exists(save / "world_info.json"))
        return {{}, kGone};
    if (Persistence::journal_pending(save))
        return {{},
                "The last save of this world was interrupted. Open it once on your own first, "
                "then host it."};
    std::vector<Entry> before;
    if (!List(save, before))
        return {{}, kUnreadable};
    std::uint64_t bytes = 0;
    for (const auto& entry : before)
        bytes += entry.bytes;

    const auto worlds = to / "worlds" / "saves";
    files::create_directories(worlds);
    if (fs::space(Filesystem::NativeFilePath(worlds)).available < bytes)
        return {{}, "There is not enough disk space for a copy of this world."};
    // Beside the saves, so that nobody lists it and a rename finishes it.
    const Draft draft{to / "worlds" / "copying" / id};
    files::remove_all(draft.path);
    files::create_directories(draft.path);
    for (const auto& entry : before) {
        if (stop.stop_requested())
            return {};
        if (entry.directory)
            files::create_directory(draft.path / entry.path);
        else
            fs::copy_file(Filesystem::NativeFilePath(save / entry.path),
                          Filesystem::NativeFilePath(draft.path / entry.path));
    }
    std::vector<Entry> after;
    if (!List(save, after) || after != before || Persistence::journal_pending(save))
        return {{}, kChanged};
    for (int number = 1; number <= kMaxCopies; ++number) {
        const auto name = id + std::string(kMark) + std::to_string(number);
        if (files::exists(files::symlink_status(worlds / name)))
            continue;
        if (stop.stop_requested())
            return {};
        fs::rename(Filesystem::NativeFilePath(draft.path),
                   Filesystem::NativeFilePath(worlds / name));
        return {name, {}};
    }
    return {{}, "There are too many copies of this world already."};
}
} // namespace

WorldCopyResult CopySavedWorld(const fs::path& from,
                               const std::string& world_id,
                               const fs::path& to,
                               const std::stop_token& stop) {
    if (!SafeId(world_id))
        return {{}, kGone};
    try {
        return Copy(from / "worlds" / "saves" / world_id, world_id, to, stop);
    } catch (const fs::filesystem_error&) {
        return {{}, kUnwritable};
    }
}

bool IsWorldCopy(std::string_view world_id) {
    const auto at = world_id.rfind(kMark);
    if (at == std::string_view::npos || at == 0)
        return false;
    const auto number = world_id.substr(at + kMark.size());
    return !number.empty() && number.find_first_not_of("0123456789") == std::string_view::npos;
}

} // namespace Luminumbra::Client
