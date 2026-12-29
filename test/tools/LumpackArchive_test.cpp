// `.lmpak` archives, through the lumpack command. Hostile archives are built here byte by
// byte from docs/mod-archive.md, so these tests also hold the format in place.
#include "../../tools/lumpack/Lumpack.h"
#include "../support/UniqueTempPath.h"

#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/mods/ModArchive.h"
#include "luminumbra_common/mods/ModSignature.h"

#include <gtest/gtest.h>
#include <lz4.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

namespace {
namespace fs = std::filesystem;
namespace mods = Luminumbra::Mods;
using nlohmann::json;

constexpr std::string_view kManifest =
    R"({"schema":"luminumbra.mod.manifest.v1","id":"test.packed","version":"1.0.0",)"
    R"("tier":"sim_data"})";

void Write(const fs::path& path, std::string_view bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
    ASSERT_EQ(fs::file_size(path), bytes.size());
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::map<std::string, std::string> Contents(const fs::path& root) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            files[entry.path().lexically_relative(root).generic_string()] = Read(entry.path());
        }
    }
    return files;
}

// 5000 bytes that LZ4 compresses well, but within the expansion limit.
std::string Rules() {
    std::string text;
    for (int line = 0; line < 200; ++line) {
        text += std::to_string(1000 + line) + " rule rule rule rule\n";
    }
    return text;
}

struct Result {
    int status;
    json document;
};

Result Invoke(const std::vector<fs::path>& arguments) {
    std::ostringstream output;
    const auto status = Luminumbra::Lumpack::Run(arguments, output);
    return {status, json::parse(output.str())};
}

std::string Number(std::uint64_t value, int bytes) {
    std::string text;
    for (int index = 0; index < bytes; ++index) {
        text += static_cast<char>((value >> (8 * index)) & 255U);
    }
    return text;
}

std::string WithChecksum(std::string content) {
    const std::vector<std::uint8_t> bytes(content.begin(), content.end());
    const auto hex = Luminumbra::Authoring::Detail::Sha256(bytes);
    for (std::size_t index = 0; index < hex.size(); index += 2) {
        content += static_cast<char>(std::stoi(hex.substr(index, 2), nullptr, 16));
    }
    return content;
}

struct File {
    std::string path;
    std::string stored;
    std::optional<std::uint64_t> size = std::nullopt;        // else the length of `stored`
    std::optional<std::uint64_t> stored_size = std::nullopt; // else the length of `stored`
};

// Writes what it is told, with a correct checksum: only the check under test can refuse it.
std::string Forge(const std::vector<File>& files,
                  std::uint32_t version = 1,
                  std::optional<std::uint32_t> count = std::nullopt) {
    std::string index = "LMPAK\r\n\x1a" + Number(version, 4) +
                        Number(count.value_or(static_cast<std::uint32_t>(files.size())), 4);
    std::string data;
    for (const auto& file : files) {
        index += Number(file.path.size(), 4) + Number(file.size.value_or(file.stored.size()), 8) +
                 Number(file.stored_size.value_or(file.stored.size()), 8) + file.path;
        data += file.stored;
    }
    return WithChecksum(index + data);
}

class LumpackArchiveTest : public testing::Test {
protected:
    void SetUp() override {
        Write(package / "mod.json", kManifest);
        Write(package / "sim/rules.json", Rules()); // compresses
        Write(package / "sim/empty.txt", "");
        Write(package / "render/Theme.rml", "theme"); // too small to compress
        std::random_device random;
        mods::SigningKey key{};
        for (auto& byte : key) {
            byte = static_cast<std::uint8_t>(random());
        }
        public_key = mods::KeyHex(mods::PublicKeyFor(key));
        Write(key_file, mods::KeyHex(key));
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(root, error);
    }
    void ExpectOk(const std::vector<fs::path>& arguments, std::string_view signature) const {
        const auto result = Invoke(arguments);
        EXPECT_EQ(result.status, 0) << result.document;
        EXPECT_EQ(result.document.value("signature", ""), signature);
    }
    // Refused by every command that reads it, with nothing written.
    void ExpectRefused(std::string_view bytes, std::string_view reason) const {
        Write(archive, bytes);
        const auto validated = Invoke({"validate", archive});
        EXPECT_EQ(validated.status, 1);
        const auto diagnostic = validated.document.at("diagnostics").at(0);
        EXPECT_EQ(diagnostic.at("code"), "content");
        EXPECT_NE(diagnostic.at("message").get<std::string>().find(reason), std::string::npos)
            << diagnostic;
        EXPECT_EQ(Invoke({"verify", archive, public_key}).document.at("signature"), "invalid");
        EXPECT_EQ(Invoke({"sign", archive, key_file}).status, 1);
        EXPECT_EQ(Read(archive), bytes);
        ExpectUnpackLeavesNothing();
    }
    void ExpectUnpackLeavesNothing(const std::vector<fs::path>& keys = {}) const {
        std::vector<fs::path> arguments{"unpack", archive, unpacked};
        arguments.insert(arguments.end(), keys.begin(), keys.end());
        const auto before = Names();
        EXPECT_EQ(Invoke(arguments).status, 1);
        EXPECT_EQ(Names(), before);
    }
    [[nodiscard]] std::vector<std::string> Names() const {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(root)) {
            names.push_back(entry.path().filename().string());
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    const fs::path root = Luminumbra::TestSupport::CreateUniqueTempDirectory("lumpack-archive-");
    const fs::path package = root / "package";
    const fs::path archive = root / "mod.lmpak";
    const fs::path unpacked = root / "unpacked";
    const fs::path key_file = root / "author.key";
    std::string public_key;
};

TEST_F(LumpackArchiveTest, RoundTripKeepsFilesAndSignature) {
    ExpectOk({"sign", package, key_file}, "trusted");
    ExpectOk({"pack", package, archive}, "unknown_key");
    EXPECT_LT(fs::file_size(archive), 2000u); // The 5000 byte file was compressed.
    ExpectOk({"verify", archive, public_key}, "trusted");
    const auto validated = Invoke({"validate", archive});
    EXPECT_EQ(validated.status, 0) << validated.document;
    EXPECT_EQ(validated.document.at("load_order"), json::array({"test.packed"}));

    ExpectOk({"unpack", archive, unpacked, public_key}, "trusted");
    EXPECT_EQ(Contents(unpacked), Contents(package));
    ExpectOk({"verify", unpacked, public_key}, "trusted");
}

TEST_F(LumpackArchiveTest, SigningAnArchiveEqualsPackingASignedFolder) {
    ExpectOk({"pack", package, archive}, "unsigned");
    ExpectOk({"sign", archive, key_file}, "trusted");
    ExpectOk({"sign", archive, key_file}, "trusted"); // replaces the old signature
    ExpectOk({"sign", package, key_file}, "trusted");
    const auto packed = root / "packed.lmpak";
    ExpectOk({"pack", package, packed}, "unknown_key");
    EXPECT_EQ(Read(archive), Read(packed));
    EXPECT_FALSE(fs::exists(root / "mod.lmpak.tmp"));
}

TEST_F(LumpackArchiveTest, SameFilesGiveTheSameBytes) {
    ExpectOk({"pack", package, archive}, "unsigned");
    // Created in another order, with other times, permissions and an empty folder.
    const auto copy = root / "copy";
    const auto files = Contents(package);
    for (auto file = files.rbegin(); file != files.rend(); ++file) {
        Write(copy / file->first, file->second);
        fs::last_write_time(copy / file->first,
                            fs::file_time_type::clock::now() - std::chrono::hours(1000));
    }
    fs::permissions(copy / "mod.json", fs::perms::owner_read);
    fs::create_directories(copy / "empty");
    const auto second = root / "second.lmpak";
    ExpectOk({"pack", copy, second}, "unsigned");
    EXPECT_EQ(Read(archive), Read(second));

    ExpectOk({"unpack", archive, unpacked}, "unsigned");
    const auto third = root / "third.lmpak";
    ExpectOk({"pack", unpacked, third}, "unsigned");
    EXPECT_EQ(Read(archive), Read(third));
}

TEST_F(LumpackArchiveTest, FormatMatchesItsDocument) {
    const auto stored = root / "stored";
    Write(stored / "mod.json", kManifest);
    Write(stored / "a/b.txt", "abc");
    ExpectOk({"pack", stored, archive}, "unsigned");
    EXPECT_EQ(Read(archive), Forge({{"a/b.txt", "abc"}, {"mod.json", std::string(kManifest)}}));
}

TEST_F(LumpackArchiveTest, EveryChangedByteIsRefused) {
    ExpectOk({"sign", package, key_file}, "trusted");
    ExpectOk({"pack", package, archive}, "unknown_key");
    const auto good = Read(archive);
    const auto parse = [](const std::string& bytes) {
        return mods::ModArchive(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    };
    ASSERT_NO_THROW(parse(good));
    // Header, index, data and checksum.
    for (std::size_t index = 0; index < good.size(); ++index) {
        auto changed = good;
        changed[index] = static_cast<char>(changed[index] ^ 1);
        EXPECT_ANY_THROW(parse(changed)) << index;
    }
    for (std::size_t size = 0; size < good.size(); ++size) {
        EXPECT_ANY_THROW(parse(good.substr(0, size))) << size;
    }
    EXPECT_ANY_THROW(parse(good + '\0'));
}

TEST_F(LumpackArchiveTest, SignatureRefusesChangesUnderACorrectedChecksum) {
    ExpectOk({"sign", package, key_file}, "trusted");
    ExpectOk({"pack", package, archive}, "unknown_key");
    const auto good = Read(archive);
    const auto content = good.substr(0, good.size() - 32);
    ASSERT_EQ(WithChecksum(content), good);
    // An attacker can correct the checksum, but then no changed byte may alter a file.
    const auto original = Contents(package);
    for (std::size_t index = 0; index < content.size(); ++index) {
        auto changed = content;
        changed[index] = static_cast<char>(changed[index] ^ 1);
        Write(archive, WithChecksum(changed));
        const auto result = Invoke({"unpack", archive, unpacked, public_key});
        if (result.status == 0) {
            EXPECT_EQ(Contents(unpacked), original) << index;
            fs::remove_all(unpacked);
        }
        EXPECT_FALSE(fs::exists(unpacked)) << index;
    }
    const auto theme = content.rfind("theme");
    ASSERT_NE(theme, content.npos);
    auto changed = content;
    changed[theme] = 'T';
    Write(archive, WithChecksum(changed));
    EXPECT_EQ(Invoke({"validate", archive}).document.at("diagnostics").at(0).at("code"),
              "signature");
    ExpectUnpackLeavesNothing();
}

TEST_F(LumpackArchiveTest, UnsafePathsAreRefused) {
    for (const std::string path : {"",
                                   "/etc/passwd",
                                   "../up",
                                   "a/../../up",
                                   "a/..",
                                   "./a",
                                   "a//b",
                                   "a/",
                                   "C:/a",
                                   "C:a",
                                   "a\\b",
                                   "..\\up",
                                   "\\\\host\\share",
                                   "a:stream",
                                   "a?",
                                   "a*",
                                   "a<b",
                                   "a|b",
                                   "a\"b",
                                   "a\nb",
                                   "a\x7f",
                                   "\xc3\xa9",
                                   "a.",
                                   "a ",
                                   "a./b"}) {
        SCOPED_TRACE(path);
        ExpectRefused(Forge({{path, "x"}}), "path ");
    }
    ExpectRefused(Forge({{std::string("a\0b", 3), "x"}}), "not portable");
    ExpectRefused(Forge({{std::string(256, 'n'), "x"}}), "unsafe name");
    std::string deep = "a";
    while (deep.size() <= mods::ModArchive::kMaxPathBytes) {
        deep += "/a";
    }
    ExpectRefused(Forge({{deep, "x"}}), "path length");
}

TEST_F(LumpackArchiveTest, WindowsDeviceNamesAreRefused) {
    for (const std::string path : {"CON",
                                   "con",
                                   "a/Nul.txt",
                                   "aux/a",
                                   "PRN.tar.gz",
                                   "com1",
                                   "LPT9.x",
                                   "COM0",
                                   "nul .txt",
                                   "CONIN$",
                                   "conout$",
                                   "clock$"}) {
        SCOPED_TRACE(path);
        ExpectRefused(Forge({{path, "x"}}), "reserved Windows name");
    }
    const auto manifest = std::string(kManifest);
    Write(archive, Forge({{"com", "x"}, {"com10", "x"}, {"console", "x"}, {"mod.json", manifest}}));
    EXPECT_EQ(Invoke({"validate", archive}).status, 0);
}

TEST_F(LumpackArchiveTest, CollidingNamesAreRefused) {
    ExpectRefused(Forge({{"a", "1"}, {"a", "2"}}), "appears twice");
    ExpectRefused(Forge({{"A", "1"}, {"a", "2"}}), "letter case");
    ExpectRefused(Forge({{"Sim/a", "1"}, {"sim/b", "2"}}), "letter case");
    ExpectRefused(Forge({{"x/Sim/a/b", "1"}, {"x/sim/a/c", "2"}}), "letter case");
    ExpectRefused(Forge({{"a", "1"}, {"a/b", "2"}}), "also a file");
    ExpectRefused(Forge({{"A/b", "1"}, {"a", "2"}}), "letter case");
    ExpectRefused(Forge({{"b", "1"}, {"a", "2"}}), "not in order");
    ExpectRefused(Forge({{"mod.signature.json/a", "1"}}), "signature is a folder");
}

TEST_F(LumpackArchiveTest, SizesCountsAndExpansionAreBounded) {
    using Archive = mods::ModArchive;
    const std::string block(8, 'x');
    // Expansion is refused from the index, before any decompression.
    ExpectRefused(Forge({{"a", block, 8 * Archive::kMaxExpansion + 1}}), "stored size");
    ExpectRefused(Forge({{"a", "", 1}}), "stored size");
    ExpectRefused(Forge({{"a", block, 7}}), "stored size");
    ExpectRefused(Forge({{"a", block, Archive::kMaxFileBytes + 1, Archive::kMaxFileBytes}}),
                  "unpacked size");
    ExpectRefused(Forge({{"a", block, ~0ULL, ~0ULL}}), "unpacked size");
    std::vector<File> large;
    for (char name = 'a'; name <= 'i'; ++name) {
        large.push_back({std::string(1, name), "", Archive::kMaxFileBytes, Archive::kMaxFileBytes});
    }
    ExpectRefused(Forge(large), "unpacked size"); // The ninth file passes 2 GiB.
    large.resize(1);
    ExpectRefused(Forge(large), "truncated");

    ExpectRefused(Forge({}, 1, ~0U), "too many");
    ExpectRefused(Forge({{"a", "x"}}, 1, 2), "truncated");
    ExpectRefused(Forge({{"a", "x"}}, 1, 0), "belong to no file");
    ExpectRefused(Forge({{"a", "x"}}, 2), "version");
    ExpectRefused(Forge({{"a", "xy", 1, 1}}), "belong to no file");
    // Folders count too: 33000 files, each in its own folder.
    std::vector<File> many;
    for (int index = 100000; index < 133000; ++index) {
        many.push_back({std::to_string(index) + "/a", ""});
    }
    ExpectRefused(Forge(many), "too many");
}

TEST_F(LumpackArchiveTest, DamagedCompressionIsRefused) {
    const std::string text(500, 'z');
    std::string block(static_cast<std::size_t>(LZ4_compressBound(500)), '\0');
    block.resize(static_cast<std::size_t>(
        LZ4_compress_default(text.data(), block.data(), 500, static_cast<int>(block.size()))));
    const File manifest{"mod.json", std::string(kManifest)};
    Write(archive, Forge({{"a", block, 500}, manifest}));
    EXPECT_EQ(Invoke({"validate", archive}).status, 0);
    // Too long and too short for the block, then a block that is not LZ4.
    ExpectRefused(Forge({{"a", block, 499}, manifest}), "compressed data");
    ExpectRefused(Forge({{"a", block, 501}, manifest}), "compressed data");
    ExpectRefused(Forge({{"a", std::string(20, '\xff'), 1000}, manifest}), "compressed data");
}

TEST_F(LumpackArchiveTest, HighlyCompressibleFileStillRoundTrips) {
    // LZ4 would exceed the reader's expansion limit here, so it is stored as it is.
    Write(package / "zeros.bin", std::string(1 << 20, '\0'));
    ExpectOk({"pack", package, archive}, "unsigned");
    EXPECT_GT(fs::file_size(archive), 1U << 20);
    ExpectOk({"unpack", archive, unpacked}, "unsigned");
    EXPECT_EQ(Contents(unpacked), Contents(package));
}

TEST_F(LumpackArchiveTest, PackRefusesWhatAReaderWouldRefuse) {
    const auto refuse = [this](std::string_view code) {
        const auto before = Names();
        const auto result = Invoke({"pack", package, archive});
        EXPECT_EQ(result.status, 1);
        EXPECT_EQ(result.document.at("diagnostics").at(0).at("code").get<std::string>(), code)
            << result.document;
        EXPECT_EQ(Names(), before);
    };
#if !defined(_WIN32)
    Write(package / "sim/CON.txt", "x");
    refuse("pack");
    fs::remove(package / "sim/CON.txt");
    Write(package / "sim/RULES.json", "x");
    refuse("pack");
    fs::remove(package / "sim/RULES.json");
    fs::create_symlink(key_file, package / "link");
    refuse("content");
    fs::remove(package / "link");
#endif
    ExpectOk({"sign", package, key_file}, "trusted");
    Write(package / "sim/rules.json", "changed");
    refuse("pack");
    fs::remove(package / "mod.json");
    refuse("manifest_missing");
}

TEST_F(LumpackArchiveTest, PackNeverOverwritesOrWritesIntoThePackage) {
    Write(archive, "keep");
    EXPECT_EQ(Invoke({"pack", package, archive}).status, 1);
    EXPECT_EQ(Read(archive), "keep");
    const auto before = Contents(package);
    EXPECT_EQ(Invoke({"pack", package, package / "own.lmpak"}).status, 1);
    EXPECT_EQ(Invoke({"pack", package, package / "sim/own.lmpak"}).status, 1);
    EXPECT_EQ(Contents(package), before);
}

TEST_F(LumpackArchiveTest, UnpackRefusesWrongSignersAndExistingDestinations) {
    ExpectOk({"pack", package, archive}, "unsigned");
    ExpectUnpackLeavesNothing({public_key}); // unsigned
    ExpectOk({"sign", archive, key_file}, "trusted");
    ExpectUnpackLeavesNothing({std::string(64, '1')}); // another signer
    EXPECT_EQ(Invoke({"unpack", archive, unpacked, "not-a-key"}).status, 2);

    fs::create_directory(unpacked);
    ExpectUnpackLeavesNothing();
    EXPECT_TRUE(fs::is_empty(unpacked));
    fs::remove(unpacked);
#if !defined(_WIN32)
    const auto victim = root / "victim";
    fs::create_directory(victim);
    fs::create_directory_symlink(victim, unpacked);
    ExpectUnpackLeavesNothing();
    EXPECT_TRUE(fs::is_empty(victim));
    fs::remove(unpacked);
    fs::create_symlink(root / "missing", unpacked);
    ExpectUnpackLeavesNothing();
    fs::remove(unpacked);
    // The archive itself may not be a link either.
    const auto link = root / "link.lmpak";
    fs::create_symlink(archive, link);
    EXPECT_EQ(Invoke({"verify", link, public_key}).status, 1);
    EXPECT_EQ(Invoke({"unpack", link, unpacked}).status, 1);
#endif
    EXPECT_FALSE(fs::exists(unpacked));
}

TEST_F(LumpackArchiveTest, FailureWhileWritingRemovesEverything) {
    ExpectOk({"pack", package, archive}, "unsigned");
    const auto before = Names();
    EXPECT_EQ(Invoke({"unpack", archive, root / "missing/destination"}).status, 1);
#if !defined(_WIN32)
    // Small files are written first; then the 5000 byte file fails, as on a full disk.
    struct rlimit old_limit {};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old_limit), 0);
    auto small = old_limit;
    small.rlim_cur = 1000;
    auto* const old_handler = std::signal(SIGXFSZ, SIG_IGN);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &small), 0);
    const auto unpack_status = Invoke({"unpack", archive, unpacked}).status;
    const auto sign_status = Invoke({"sign", package, key_file}).status;
    small.rlim_cur = 100;
    EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &small), 0);
    const auto pack_status = Invoke({"pack", package, root / "second.lmpak"}).status;
    EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &old_limit), 0);
    std::signal(SIGXFSZ, old_handler);
    EXPECT_EQ(unpack_status, 1);
    EXPECT_EQ(sign_status, 0); // The limit itself does not break small files.
    EXPECT_EQ(pack_status, 1);
#endif
    EXPECT_EQ(Names(), before);
}

TEST_F(LumpackArchiveTest, ManifestRulesMatchThoseOfAFolder) {
    const auto code = [this](const std::string& bytes) {
        Write(archive, bytes);
        ExpectUnpackLeavesNothing();
        const auto result = Invoke({"validate", archive});
        EXPECT_EQ(result.status, 1);
        return result.document.at("diagnostics").at(0).at("code").get<std::string>();
    };
    EXPECT_EQ(code(Forge({{"a", "x"}})), "manifest_missing");
    EXPECT_EQ(code(Forge({})), "manifest_missing");
    EXPECT_EQ(code(Forge({{"mod.json", "{"}})), "manifest");
    EXPECT_EQ(code(Forge({{"mod.json", std::string(65537, ' ')}})), "manifest_size");
    auto cosmetic = json::parse(kManifest);
    cosmetic["tier"] = "client_cosmetic";
    EXPECT_EQ(code(Forge({{"SIM/a", "x"}, {"mod.json", cosmetic.dump()}})), "content");
}
} // namespace
