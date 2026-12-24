#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Mods {

// The files of one mod package, from a folder or from an archive.
struct PackageFiles {
    std::vector<std::string> paths; // sorted by bytes, '/' separated, relative
    // Returns the whole file. Throws if it is absent, unreadable or larger than `limit`.
    std::function<std::vector<std::uint8_t>(const std::string& path, std::uint64_t limit)> read;
};

// A `.lmpak` file, checked completely when it is constructed. Archives are untrusted
// input: docs/mod-archive.md lists the format and everything that is refused. The bytes
// are owned, so a file replaced on disk cannot change what was checked.
// Every function here throws std::exception on refusal.
class ModArchive {
public:
    static constexpr std::uint64_t kMaxArchiveBytes = 1024ULL * 1024 * 1024;
    static constexpr std::uint64_t kMaxUnpackedBytes = 2048ULL * 1024 * 1024;
    static constexpr std::uint64_t kMaxFileBytes = 256ULL * 1024 * 1024;
    static constexpr std::uint64_t kMaxExpansion = 64;
    static constexpr std::size_t kMaxEntries = 65536; // files and folders together
    static constexpr std::size_t kMaxPathBytes = 1024;
    static constexpr std::size_t kMaxNameBytes = 255;
    static constexpr std::size_t kMaxPathStorageBytes = 16U * 1024 * 1024;

    explicit ModArchive(std::vector<std::uint8_t> bytes);
    static ModArchive Open(const std::filesystem::path& path);
    // The same files give the same bytes. The result passes the checks of a reader.
    static ModArchive Pack(const PackageFiles& files);

    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return m_bytes;
    }
    // The result refers to this archive, which must outlive it.
    [[nodiscard]] PackageFiles files() const;
    // Creates `destination`, which must not exist. A failure leaves nothing behind.
    void Unpack(const std::filesystem::path& destination) const;

private:
    struct Entry {
        std::string path;
        std::size_t size = 0;
        std::size_t offset = 0;
        std::size_t stored = 0;
    };
    void ReadIndex();
    [[nodiscard]] std::vector<std::uint8_t> Decode(const Entry& entry) const;

    std::vector<std::uint8_t> m_bytes;
    std::vector<Entry> m_entries;       // sorted by path
    std::vector<std::string> m_folders; // sorted, so a parent precedes its children
};

// Links and unsafe names are refused. See ContentVfs for the limits.
PackageFiles OpenPackageFolder(const std::filesystem::path& root);

// True for a regular file, which can only be an archive. Links are not followed.
bool IsArchivePath(const std::filesystem::path& path);

// A new folder with an unpredictable name, deleted with its contents unless released.
class TemporaryFolder {
public:
    // The name is `prefix` followed by random digits.
    explicit TemporaryFolder(const std::filesystem::path& prefix);
    ~TemporaryFolder();
    TemporaryFolder(const TemporaryFolder&) = delete;
    TemporaryFolder& operator=(const TemporaryFolder&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return m_path;
    }
    void RenameTo(const std::filesystem::path& destination);

private:
    std::filesystem::path m_path;
};

void WriteNewFile(const std::filesystem::path& path, std::span<const std::uint8_t> bytes);

} // namespace Luminumbra::Mods
