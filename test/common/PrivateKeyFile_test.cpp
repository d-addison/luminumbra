#include "../support/UniqueTempPath.h"

#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_server/HostSecret.h"
#include "luminumbra_server/PrivateKeyFile.h"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <system_error>
#include <thread>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {
namespace fs = std::filesystem;
namespace Net = Luminumbra::Net;
using namespace Luminumbra::Server;

class PrivateKeyFileTest : public testing::Test {
protected:
    const fs::path folder =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_private_key_");
    const fs::path file = folder / "saves" / "session_host.key";
    Net::SessionCredential secret{};
    std::string error;

    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(folder, ignored);
    }
    // Drafts of a key hold a secret too, so none may stay.
    std::ptrdiff_t Files() const {
        return std::distance(fs::directory_iterator(file.parent_path()), {});
    }
    static std::string Text(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
};

TEST_F(PrivateKeyFileTest, AFileIsNeverReplaced) {
    const std::array<std::uint8_t, 3> first{1, 2, 3};
    const std::array<std::uint8_t, 3> second{4, 5, 6};
    std::array<std::uint8_t, 3> read{};
    EXPECT_EQ(ReadPrivateFile(file, read), PrivateFileRead::Missing);
    EXPECT_EQ(CreatePrivateFile(file, first), PrivateFileCreate::Ok);
    EXPECT_EQ(CreatePrivateFile(file, second), PrivateFileCreate::Exists);
    EXPECT_EQ(ReadPrivateFile(file, read), PrivateFileRead::Ok);
    EXPECT_EQ(read, first);
    EXPECT_EQ(Files(), 1);
}

TEST_F(PrivateKeyFileTest, FirstRunsAtOnceAgreeOnOneKey) {
    for (int round = 0; round < 20; ++round) {
        std::array<Net::SessionCredential, 4> keys{};
        std::array<bool, 4> opened{};
        std::barrier start(4);
        {
            std::array<std::jthread, 4> runs;
            for (std::size_t i = 0; i < runs.size(); ++i)
                runs[i] = std::jthread([&, i] {
                    std::string ignored;
                    start.arrive_and_wait();
                    opened[i] = OpenHostSecret(file, keys[i], ignored);
                });
        }
        for (std::size_t i = 0; i < keys.size(); ++i) {
            EXPECT_TRUE(opened[i]);
            EXPECT_EQ(keys[i], keys[0]);
        }
        EXPECT_NE(keys[0], Net::SessionCredential{});
        EXPECT_EQ(Files(), 1);
        fs::remove(file);
    }
}

TEST_F(PrivateKeyFileTest, OnlyARegularFileIsAKey) {
    fs::create_directories(file);
    EXPECT_FALSE(OpenHostSecret(file, secret, error));
    EXPECT_NE(error.find("session_host.key"), std::string::npos) << error;
    EXPECT_TRUE(fs::is_directory(file));
}

TEST_F(PrivateKeyFileTest, NoRandomBytesMakeNoKey) {
    Net::Detail::SetSessionRandomForTests([](std::span<std::uint8_t>) { return false; });
    const bool opened = OpenHostSecret(file, secret, error);
    Net::Detail::SetSessionRandomForTests(nullptr);
    EXPECT_FALSE(opened);
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(secret, Net::SessionCredential{});
    EXPECT_FALSE(fs::exists(file));
}

#if !defined(_WIN32)
TEST_F(PrivateKeyFileTest, ALinkIsNotFollowed) {
    fs::create_directories(file.parent_path());
    const auto other = folder / "other";
    // One to a file with the right size, and one to a file that a write would create.
    for (const bool exists : {true, false}) {
        if (exists)
            std::ofstream(other, std::ios::binary) << std::string(32, 'a');
        fs::create_symlink(other, file);
        EXPECT_FALSE(OpenHostSecret(file, secret, error));
        EXPECT_TRUE(fs::is_symlink(file));
        EXPECT_EQ(fs::exists(other), exists);
        if (exists) {
            EXPECT_EQ(Text(other), std::string(32, 'a'));
        }
        fs::remove(file);
        fs::remove(other);
    }
    EXPECT_EQ(Files(), 0);
}

TEST_F(PrivateKeyFileTest, APipeDoesNotStopTheGame) {
    fs::create_directories(file.parent_path());
    ASSERT_EQ(::mkfifo(file.c_str(), 0600), 0);
    EXPECT_FALSE(OpenHostSecret(file, secret, error));
}

TEST_F(PrivateKeyFileTest, IsClosedToOthersUnderAnyMask) {
    const auto mask = ::umask(0);
    const bool opened = OpenHostSecret(file, secret, error);
    ::umask(mask);
    ASSERT_TRUE(opened) << error;
    EXPECT_EQ(fs::status(file).permissions(), fs::perms::owner_read | fs::perms::owner_write);
}
#endif
} // namespace
