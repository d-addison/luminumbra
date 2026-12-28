#include "luminumbra_common/authoring/ParticleBake.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra::Authoring;
using Luminumbra::Filesystem::GenericUtf8PathString;
using Json = nlohmann::json;

int Print(const Json& value, int status) {
    std::cout << value.dump(-1, ' ', true, Json::error_handler_t::replace) << '\n';
    std::cout.flush();
    return std::cout ? status : 1;
}

int Report(const std::vector<ParticleDiagnostic>& diagnostics) {
    return Print({{"ok", diagnostics.empty()}, {"diagnostics", diagnostics}},
                 diagnostics.empty() ? 0 : 1);
}

int Usage() {
    return Report({{"",
                    "usage",
                    "",
                    "Invalid arguments",
                    "lumfx schema | check FILE | fmt FILE | refresh FILE | bake FILE OUTPUT "
                    "| verify BAKE [SOURCE] [--json]"}});
}

bool MayReplace(const ParticleSystemData& system, bool bake, const ParticleFileId& present) {
    const auto& inputs = system.inputFiles();
    if (!bake)
        return !inputs.empty() && present == inputs.front();
    return std::find(inputs.begin(), inputs.end(), present) == inputs.end();
}

// Reserve a sibling exclusively. A crash leaves an unrelated name and a failed write
// never truncates an existing file. Only fmt and refresh can replace the source itself.
bool Publish(const fs::path& output,
             std::string_view content,
             const ParticleSystemData& system,
             bool bake) {
    const auto leaf = output.filename();
    if (leaf.empty() || leaf == "." || leaf == "..")
        return false;
    const auto folder = output.has_parent_path() ? output.parent_path() : fs::path(".");
    std::random_device random;
    const auto temporary = [&] {
        return fs::path(".lumfx-" + std::to_string(random()) + "-" + std::to_string(random()) +
                        ".tmp");
    };
#if defined(_WIN32) && !defined(__CYGWIN__)
    using namespace Luminumbra::Filesystem;
    if (leaf.native().find(L':') != std::wstring::npos)
        return false;
    const VerifiedFileInput parent(CanonicalPath(folder), VerifiedFileInput::Kind::Directory);
    const auto target = NativeFilePath(parent.resolved_path() / leaf);
    const auto permitted = [&] {
        if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES)
            return bake && GetLastError() == ERROR_FILE_NOT_FOUND;
        try {
            const VerifiedFileInput current(parent, leaf);
            return MayReplace(system, bake, current.identity());
        } catch (const std::exception&) {
            return false;
        }
    };
    if (!permitted())
        return false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto stage = NativeFilePath(parent.resolved_path() / temporary());
        HANDLE handle = CreateFileW(
            stage.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS)
                continue;
            return false;
        }
        DWORD written = 0;
        const bool complete =
            WriteFile(
                handle, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == content.size();
        const bool closed = CloseHandle(handle) != 0;
        if (complete && closed && permitted() &&
            MoveFileExW(stage.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
            return true;
        DeleteFileW(stage.c_str());
        return false;
    }
#else
    struct Folder {
        int fd;
        ~Folder() {
            if (fd >= 0)
                ::close(fd);
        }
    } parent{::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (parent.fd < 0)
        return false;
    const auto permitted = [&] {
        struct stat info {};
        if (::fstatat(parent.fd, leaf.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
            return bake && errno == ENOENT;
        return S_ISREG(info.st_mode) && MayReplace(system,
                                                   bake,
                                                   {static_cast<std::uint64_t>(info.st_dev),
                                                    static_cast<std::uint64_t>(info.st_ino),
                                                    0});
    };
    if (!permitted())
        return false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto stage = temporary();
        const int fd = ::openat(
            parent.fd, stage.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            return false;
        }
        while (!content.empty()) {
            const auto count = ::write(fd, content.data(), content.size());
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            content.remove_prefix(static_cast<std::size_t>(count));
        }
        if (::close(fd) == 0 && content.empty() && permitted() &&
            ::renameat(parent.fd, stage.c_str(), parent.fd, leaf.c_str()) == 0)
            return true;
        ::unlinkat(parent.fd, stage.c_str(), 0);
        return false;
    }
#endif
    return false;
}

int Run(const std::vector<fs::path>& args) {
    if (args.size() == 1 && args.front() == "schema")
        return Print(ParticleSystemSchema(), 0);
    if (args.size() < 2)
        return Usage();
    const auto& command = args.front();
    if (command == "verify") {
        if (args.size() > 3)
            return Usage();
        std::string digest;
        if (args.size() == 3) {
            const auto companion = ReadParticleSystem(args.back());
            if (!companion.system)
                return Report(companion.diagnostics);
            digest = companion.system->sourceDigest();
        }
        return Report(ReadParticleBake(args.at(1), digest).diagnostics);
    }
    const bool bake = command == "bake";
    if ((bake && args.size() != 3) ||
        (!bake &&
         (args.size() != 2 || (command != "check" && command != "fmt" && command != "refresh"))))
        return Usage();

    const auto& input = args.at(1);
    const auto mode = command == "refresh" ? ParticleChecksums::Refresh : ParticleChecksums::Verify;
    const auto parsed = ReadParticleSystem(input, mode);
    if (!parsed.system || command == "check")
        return Report(parsed.diagnostics);

    const auto& output = args.back();
    bool written = false;
    try {
        if (bake) {
            const auto bytes = BakeParticleSystem(*parsed.system);
            written = Publish(output,
                              {reinterpret_cast<const char*>(bytes.data()), bytes.size()},
                              *parsed.system,
                              true);
        } else {
            written = Publish(output, parsed.system->formatted(), *parsed.system, false);
        }
    } catch (const std::exception&) {
        written = false;
    }
    if (!written)
        return Report({{GenericUtf8PathString(output),
                        "output",
                        "",
                        "Cannot replace file",
                        "writable directory and destination distinct from other inputs"}});
    return Report({});
}
} // namespace

#if defined(_WIN32) && !defined(__CYGWIN__)
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
#if defined(_WIN32) && !defined(__CYGWIN__)
        if (_setmode(_fileno(stdout), _O_BINARY) == -1)
            return 1;
#endif
        if (argc < 2 || argc > 5)
            return Usage();
        std::vector<fs::path> args;
        bool json = false;
        for (int i = 1; i < argc; ++i) {
            fs::path argument(argv[i]);
            if (argument == "--json") {
                if (json)
                    return Usage();
                json = true;
            } else {
                args.push_back(argument);
            }
        }
        return Run(args);
    } catch (const std::exception&) {
        return Report({{"", "io", "", "Cannot process arguments or file", "valid paths"}});
    }
}
