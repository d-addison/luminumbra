#include "app/RuntimeRoot.h"
#include "luminumbra_common/core/FilesystemPath.h"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Luminumbra::Client::App {

namespace {

bool HasRuntimeAssets(const std::filesystem::path& path) {
    std::error_code ec;
    for (const std::string_view sentinel : kRuntimeRootSentinels) {
        if (!std::filesystem::exists(path / sentinel, ec)) {
            return false;
        }
    }
    return true;
}

} // namespace

std::filesystem::path ResolveRuntimeRoot(const char* argv0,
                                         const std::filesystem::path& explicit_root) {
    if (!explicit_root.empty()) {
        std::error_code error;
        bool has_files = true;
        for (const std::string_view sentinel : kRuntimeRootSentinels) {
            if (!std::filesystem::is_regular_file(explicit_root / sentinel, error) || error) {
                has_files = false;
                break;
            }
        }
        if (!Filesystem::IsAbsolutePath(explicit_root) ||
            !std::filesystem::is_directory(explicit_root, error) || error || !has_files) {
            std::string message =
                "--runtime-root must be an existing absolute directory containing ";
            for (std::size_t i = 0; i < kRuntimeRootSentinels.size(); ++i) {
                message += i == 0 ? "" : i + 1 == kRuntimeRootSentinels.size() ? " and " : ", ";
                message += kRuntimeRootSentinels[i];
            }
            throw std::invalid_argument(message + ": " + explicit_root.string());
        }
        return explicit_root;
    }
    std::vector<std::filesystem::path> candidates;

    std::error_code ec;
    Filesystem::AppendRuntimeRootCandidates(candidates, std::filesystem::current_path(ec));
    if (argv0 && argv0[0] != '\0') {
        Filesystem::AppendRuntimeRootCandidates(candidates,
                                                std::filesystem::path(argv0).parent_path());
    }

    for (const std::filesystem::path& candidate : candidates) {
        if (HasRuntimeAssets(candidate)) {
            // The UNC candidate is already normalized by Win32. Older MinGW
            // weakly_canonical() loses its share root; keep the usable path.
            if (Filesystem::IsWindowsUncPath(candidate)) {
                return candidate;
            }
            std::filesystem::path canonical = std::filesystem::weakly_canonical(candidate, ec);
            return ec ? candidate : canonical;
        }
    }

    return std::filesystem::current_path(ec);
}

std::string RuntimeRootString(const std::filesystem::path& root_dir) {
    std::string root_path = Filesystem::GenericPathString(root_dir);
    if (!root_path.empty() && root_path.back() != '/') {
        root_path.push_back('/');
    }
    return root_path;
}

} // namespace Luminumbra::Client::App
