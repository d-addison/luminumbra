#include "ModArchive.h"

#include "ModSignature.h"
#include "authoring/PrefabDigest.h"
#include "core/CaptureContentPaths.h"
#include "core/FilesystemPath.h"
#include "vfs/ContentVfs.h"

#include <lz4.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace Luminumbra::Mods {
namespace {
namespace fs = std::filesystem;

constexpr auto kMagic = std::to_array<std::uint8_t>({'L', 'M', 'P', 'A', 'K', '\r', '\n', 0x1a});
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kChecksumBytes = 32;
static_assert(ModArchive::kMaxFileBytes == kMaxSignedFileBytes);
static_assert(ModArchive::kMaxFileBytes <= LZ4_MAX_INPUT_SIZE);

[[noreturn]] void Refuse(std::string_view reason) {
    throw std::runtime_error("mod archive: " + std::string(reason));
}

[[noreturn]] void RefusePath(std::string_view reason, std::string_view path) {
    Refuse(std::string(reason) + ": " + std::string(path));
}

template<typename Number>
void Put(std::vector<std::uint8_t>& bytes, Number value) {
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        bytes.push_back(static_cast<std::uint8_t>(value >> (8 * index)));
    }
}

// Reads forward and never past the end that it was given.
class Cursor {
public:
    explicit Cursor(std::span<const std::uint8_t> bytes)
        : m_bytes(bytes) {}

    std::span<const std::uint8_t> Take(std::size_t count) {
        if (count > m_bytes.size() - m_offset) {
            Refuse("truncated");
        }
        const auto taken = m_bytes.subspan(m_offset, count);
        m_offset += count;
        return taken;
    }
    template<typename Number>
    Number TakeNumber() {
        Number value = 0;
        const auto bytes = Take(sizeof(Number));
        for (std::size_t index = 0; index < sizeof(Number); ++index) {
            value |= static_cast<Number>(static_cast<Number>(bytes[index]) << (8 * index));
        }
        return value;
    }
    [[nodiscard]] std::size_t offset() const noexcept {
        return m_offset;
    }

private:
    std::span<const std::uint8_t> m_bytes;
    std::size_t m_offset = 0;
};

std::array<std::uint8_t, kChecksumBytes> Checksum(std::span<const std::uint8_t> bytes) {
    std::array<std::uint8_t, kChecksumBytes> checksum{};
    if (!ParseKeyHex(Authoring::Detail::Sha256(bytes), checksum)) {
        Refuse("checksum failed");
    }
    return checksum;
}

// Paths hold ASCII only, so this does not depend on a locale.
std::string FoldCase(std::string_view text) {
    std::string folded(text);
    for (auto& character : folded) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return folded;
}

// Windows opens a device for these names, whatever the folder or extension.
bool IsWindowsDevice(std::string_view name) {
    auto base = FoldCase(name.substr(0, name.find('.')));
    base.erase(base.find_last_not_of(' ') + 1);
    if (base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt"))) {
        return base[3] >= '0' && base[3] <= '9';
    }
    constexpr std::array<std::string_view, 7> devices{
        "con", "prn", "aux", "nul", "conin$", "conout$", "clock$"};
    return std::find(devices.begin(), devices.end(), base) != devices.end();
}

void CheckPath(std::string_view path) {
    if (path.empty() || path.size() > ModArchive::kMaxPathBytes) {
        Refuse("path length is out of range");
    }
    for (const char character : path) {
        if (character < ' ' || character > '~' ||
            std::string_view("\\:*?\"<>|").find(character) != std::string_view::npos) {
            RefusePath("path has a character that is not portable", path);
        }
    }
    for (std::size_t begin = 0; begin <= path.size();) {
        const auto end = std::min(path.find('/', begin), path.size());
        const auto name = path.substr(begin, end - begin);
        // This also covers absolute paths and "..".
        if (name.empty() || name.back() == '.' || name.back() == ' ' ||
            name.size() > ModArchive::kMaxNameBytes) {
            RefusePath("path has an unsafe name", path);
        }
        if (IsWindowsDevice(name)) {
            RefusePath("path has a reserved Windows name", path);
        }
        begin = end + 1;
    }
}

// Finds paths that would share one file or folder on a file system that ignores case.
class NameRegistry {
public:
    void Add(const std::string& path) {
        if (!Insert(path, false)) {
            RefusePath("path appears twice, or differs only by letter case", path);
        }
        // A known folder already registered its own parents, so stop there.
        for (auto end = path.rfind('/'); end != path.npos; end = path.rfind('/', end - 1)) {
            const auto folder = path.substr(0, end);
            if (Insert(folder, true)) {
                continue;
            }
            const auto& known = m_names.at(FoldCase(folder));
            if (!known.folder || known.spelling != folder) {
                RefusePath("folder is also a file, or differs only by letter case", path);
            }
            break;
        }
    }
    [[nodiscard]] std::vector<std::string> SortedFolders() const {
        std::vector<std::string> folders;
        for (const auto& [folded, name] : m_names) {
            if (name.folder) {
                folders.push_back(name.spelling);
            }
        }
        std::sort(folders.begin(), folders.end());
        return folders;
    }

private:
    struct Name {
        std::string spelling;
        bool folder;
    };
    bool Insert(const std::string& spelling, bool folder) {
        if (!m_names.try_emplace(FoldCase(spelling), Name{spelling, folder}).second) {
            return false;
        }
        m_bytes += spelling.size();
        if (m_names.size() > ModArchive::kMaxEntries ||
            m_bytes > ModArchive::kMaxPathStorageBytes) {
            Refuse("too many files or folders");
        }
        return true;
    }
    std::map<std::string, Name> m_names;
    std::size_t m_bytes = 0;
};

std::vector<std::uint8_t> ReadAll(Filesystem::VerifiedFileInput& input, std::uint64_t limit) {
    if (input.size() > limit) {
        throw std::runtime_error("mod package file is too large");
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(input.size()));
    const auto buffer = std::make_unique<std::array<char, 65536>>();
    while (const auto count = input.read(*buffer)) {
        if (count > input.size() - bytes.size()) {
            throw std::runtime_error("mod package file grew while reading");
        }
        bytes.insert(bytes.end(), buffer->data(), buffer->data() + count);
    }
    if (bytes.size() != input.size()) {
        throw std::runtime_error("mod package file changed while reading");
    }
    return bytes;
}

// Appends the stored form: an LZ4 block if that is smaller and within the reader's
// expansion limit, else the bytes themselves. Returns the stored size.
std::size_t AppendStored(std::vector<std::uint8_t>& data, const std::vector<std::uint8_t>& file) {
    const auto start = data.size();
    const auto size = static_cast<int>(file.size());
    if (size > 0) {
        const auto bound = LZ4_compressBound(size);
        data.resize(start + static_cast<std::size_t>(bound));
        const auto stored = static_cast<std::size_t>(
            LZ4_compress_default(reinterpret_cast<const char*>(file.data()),
                                 reinterpret_cast<char*>(data.data() + start),
                                 size,
                                 bound));
        data.resize(start + stored);
        if (stored > 0 && stored < file.size() &&
            file.size() <= stored * ModArchive::kMaxExpansion) {
            return stored;
        }
        data.resize(start);
    }
    data.insert(data.end(), file.begin(), file.end());
    return file.size();
}
} // namespace

ModArchive::ModArchive(std::vector<std::uint8_t> bytes)
    : m_bytes(std::move(bytes)) {
    ReadIndex();
    for (const auto& entry : m_entries) {
        (void)Decode(entry); // Refuse a damaged block before anything uses the archive.
    }
}

ModArchive ModArchive::Open(const fs::path& path) {
    if (!IsArchivePath(path)) {
        Refuse("not a regular file");
    }
    Filesystem::VerifiedFileInput input(
        Filesystem::LexicallyNormalPath(Filesystem::AbsolutePath(path)));
    return ModArchive(ReadAll(input, kMaxArchiveBytes));
}

void ModArchive::ReadIndex() {
    if (m_bytes.size() > kMaxArchiveBytes) {
        Refuse("too large");
    }
    if (m_bytes.size() < kChecksumBytes) {
        Refuse("truncated");
    }
    const auto content =
        std::span<const std::uint8_t>(m_bytes).first(m_bytes.size() - kChecksumBytes);
    Cursor cursor(content);
    if (!std::ranges::equal(cursor.Take(kMagic.size()), kMagic)) {
        Refuse("not an .lmpak file");
    }
    if (cursor.TakeNumber<std::uint32_t>() != kVersion) {
        Refuse("unsupported version");
    }
    if (!std::ranges::equal(std::span<const std::uint8_t>(m_bytes).last(kChecksumBytes),
                            Checksum(content))) {
        Refuse("damaged: the checksum does not match");
    }
    const auto count = cursor.TakeNumber<std::uint32_t>();
    if (count > kMaxEntries) {
        Refuse("too many files or folders");
    }
    NameRegistry names;
    std::uint64_t unpacked = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto path_bytes = cursor.TakeNumber<std::uint32_t>();
        const auto size = cursor.TakeNumber<std::uint64_t>();
        const auto stored = cursor.TakeNumber<std::uint64_t>();
        const auto text = cursor.Take(path_bytes);
        std::string path(text.begin(), text.end());
        CheckPath(path);
        if (size > kMaxFileBytes || size > kMaxUnpackedBytes - unpacked) {
            RefusePath("unpacked size is over the limit", path);
        }
        unpacked += size;
        // Both sizes are now below 2^28, so the product cannot overflow.
        if (stored > size || size > stored * kMaxExpansion) {
            RefusePath("stored size is out of range", path);
        }
        names.Add(path);
        if (!m_entries.empty() && !Vfs::Utf8ByteLess{}(m_entries.back().path, path)) {
            RefusePath("files are not in order", path);
        }
        m_entries.push_back(
            {std::move(path), static_cast<std::size_t>(size), 0, static_cast<std::size_t>(stored)});
    }
    for (auto& entry : m_entries) {
        entry.offset = cursor.offset();
        (void)cursor.Take(entry.stored);
    }
    if (cursor.offset() != content.size()) {
        Refuse("has bytes that belong to no file");
    }
    m_folders = names.SortedFolders();
    if (std::ranges::binary_search(m_folders, kSignatureFileName)) {
        Refuse("the signature is a folder");
    }
}

std::vector<std::uint8_t> ModArchive::Decode(const Entry& entry) const {
    const auto stored = bytes().subspan(entry.offset, entry.stored);
    if (entry.stored == entry.size) {
        return {stored.begin(), stored.end()};
    }
    std::vector<std::uint8_t> file(entry.size);
    const auto size = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()),
                                          reinterpret_cast<char*>(file.data()),
                                          static_cast<int>(stored.size()),
                                          static_cast<int>(file.size()));
    if (size < 0 || static_cast<std::size_t>(size) != file.size()) {
        RefusePath("compressed data is damaged", entry.path);
    }
    return file;
}

PackageFiles ModArchive::files() const {
    PackageFiles files;
    for (const auto& entry : m_entries) {
        files.paths.push_back(entry.path);
    }
    files.read = [this](const std::string& path, std::uint64_t limit) {
        const auto entry =
            std::ranges::lower_bound(m_entries, path, Vfs::Utf8ByteLess{}, &Entry::path);
        if (entry == m_entries.end() || entry->path != path || entry->size > limit) {
            throw std::runtime_error("mod package file is absent or too large");
        }
        return Decode(*entry);
    };
    return files;
}

ModArchive ModArchive::Pack(const PackageFiles& files) {
    if (files.paths.size() > kMaxEntries) {
        Refuse("too many files or folders");
    }
    std::vector<std::uint8_t> archive(kMagic.begin(), kMagic.end());
    Put(archive, kVersion);
    Put(archive, static_cast<std::uint32_t>(files.paths.size()));
    std::vector<std::uint8_t> data;
    std::uint64_t unpacked = 0;
    for (const auto& path : files.paths) {
        CheckPath(path);
        const auto file = files.read(path, kMaxFileBytes);
        unpacked += file.size();
        if (unpacked > kMaxUnpackedBytes) {
            Refuse("unpacked size is over the limit");
        }
        const auto stored = AppendStored(data, file);
        if (data.size() > kMaxArchiveBytes) {
            Refuse("too large");
        }
        Put(archive, static_cast<std::uint32_t>(path.size()));
        Put(archive, static_cast<std::uint64_t>(file.size()));
        Put(archive, static_cast<std::uint64_t>(stored));
        archive.insert(archive.end(), path.begin(), path.end());
    }
    archive.insert(archive.end(), data.begin(), data.end());
    data = {};
    const auto checksum = Checksum(archive);
    archive.insert(archive.end(), checksum.begin(), checksum.end());
    return ModArchive(std::move(archive));
}

void ModArchive::Unpack(const fs::path& destination) const {
    auto target = Filesystem::LexicallyNormalPath(Filesystem::AbsolutePath(destination));
    if (target.filename().empty()) {
        target = target.parent_path(); // "folder/"
    }
    target = Filesystem::NativeFilePath(target);
    // symlink_status: a dangling link is an existing destination too.
    if (fs::exists(fs::symlink_status(target))) {
        Refuse("the destination already exists");
    }
    auto prefix = target;
    prefix += ".tmp-";
    TemporaryFolder staging(prefix);
    const auto resolve = [&staging](const std::string& path) {
        auto resolved = staging.path();
        for (const auto& name : Filesystem::PathFromUtf8(path)) {
            resolved /= name;
        }
        return resolved;
    };
    for (const auto& folder : m_folders) {
        fs::create_directory(resolve(folder));
    }
    for (const auto& entry : m_entries) {
        WriteNewFile(resolve(entry.path), Decode(entry));
    }
    staging.RenameTo(target);
}

PackageFiles OpenPackageFolder(const fs::path& root) {
    const auto vfs = std::make_shared<Vfs::ContentVfs>();
    vfs->AddMount(root, Vfs::ContentResidency::SimData);
    (void)vfs->Open(kSignatureFileName); // Throws if the signature is a folder.
    PackageFiles files;
    std::vector<std::string> folders{std::string()};
    while (!folders.empty()) {
        const auto folder = std::move(folders.back());
        folders.pop_back();
        const auto entries = folder.empty() ? vfs->ListDirectory() : vfs->ListDirectory(folder);
        for (const auto& entry : entries) {
            auto path = folder.empty() ? entry.name : folder + '/' + entry.name;
            (entry.directory ? folders : files.paths).push_back(std::move(path));
        }
    }
    std::sort(files.paths.begin(), files.paths.end(), Vfs::Utf8ByteLess{});
    files.read = [vfs](const std::string& path, std::uint64_t limit) {
        const auto input = vfs->Open(path);
        if (!input) {
            throw std::runtime_error("mod package file is absent");
        }
        return ReadAll(*input, limit);
    };
    return files;
}

bool IsArchivePath(const fs::path& path) {
    std::error_code error;
    return fs::is_regular_file(fs::symlink_status(path, error));
}

TemporaryFolder::TemporaryFolder(const std::filesystem::path& prefix) {
    std::random_device random;
    std::string suffix;
    for (int digit = 0; digit < 32; ++digit) {
        suffix += "0123456789abcdef"[random() & 15U];
    }
    auto path = prefix;
    path += suffix;
    if (!fs::create_directory(path)) {
        throw std::runtime_error("temporary folder already exists");
    }
    m_path = std::move(path); // Only now is it ours to delete.
}

TemporaryFolder::~TemporaryFolder() {
    if (!m_path.empty()) {
        std::error_code error;
        fs::remove_all(m_path, error);
    }
}

void TemporaryFolder::RenameTo(const fs::path& destination) {
    fs::rename(m_path, destination);
    m_path.clear();
}

void WriteNewFile(const fs::path& path, std::span<const std::uint8_t> bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) {
        throw std::runtime_error("mod package file cannot be written");
    }
}

} // namespace Luminumbra::Mods
