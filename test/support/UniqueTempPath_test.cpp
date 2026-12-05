#include "UniqueTempPath.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Luminumbra::TestSupport::ScopedTempFile;
} // namespace

TEST(UniqueTempPath, StemHashesTheCompleteUnsanitisedTestNameBeforeTruncation) {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    ASSERT_NE(info, nullptr);
    const auto name = std::string(info->test_suite_name()) + "." + info->name();
    // Frozen local fold, deliberately independent of the shared helper.
    std::uint32_t hash = 2166136261U;
    for (const char character : name) {
        hash ^= static_cast<unsigned char>(character);
        hash *= 16777619U;
    }
    auto hex = Luminumbra::TestSupport::detail::CompactHex(hash);
    hex.insert(0, 8 - hex.size(), '0');
    auto shortened = name.substr(0, 24);
    shortened[shortened.find('.')] = '_';
    const auto prefix = "utility-" + shortened + "_" + hex + "_";
    EXPECT_EQ(Luminumbra::TestSupport::detail::UniqueTempStem("utility-").find(prefix), 0u);
}

TEST(UniqueTempPath, SamePrefixFilesHaveDistinctReservedDirectoriesAndCleanUp) {
    fs::path first_directory;
    fs::path second_directory;
    {
        const ScopedTempFile first("luminumbra-temp-path-", ".json");
        const ScopedTempFile second("luminumbra-temp-path-", ".json");
        first_directory = first.Path().parent_path();
        second_directory = second.Path().parent_path();

        EXPECT_NE(first.Path(), second.Path());
        EXPECT_NE(first_directory, second_directory);
        ASSERT_TRUE(fs::is_directory(first_directory));
        ASSERT_TRUE(fs::is_directory(second_directory));
        EXPECT_FALSE(fs::exists(first.Path()));
        EXPECT_FALSE(fs::exists(second.Path()));
        EXPECT_EQ(first.Path().extension(), fs::path(".json"));
        EXPECT_EQ(second.Path().extension(), fs::path(".json"));

        std::ofstream output(first.Path());
        ASSERT_TRUE(output.is_open());
        output << "first";
        ASSERT_TRUE(output.good());
        EXPECT_FALSE(fs::exists(second.Path()));
    }
    EXPECT_FALSE(fs::exists(first_directory));
    EXPECT_FALSE(fs::exists(second_directory));
}

TEST(UniqueTempPath, ReservationSkipsPreExistingFileAndReservedDirectoryCandidates) {
    // An owned workspace isolates the deterministic candidates and cleans up
    // both the blocker and all reserved directories on fatal assertions too.
    const ScopedTempFile workspace("luminumbra-temp-collision-", ".unused");
    const auto root = workspace.Path().parent_path();
    const auto occupied = root / "candidate_0";
    {
        std::ofstream blocker(occupied);
        ASSERT_TRUE(blocker.is_open());
        blocker << "keep";
        ASSERT_TRUE(blocker.good());
    }
    ASSERT_TRUE(fs::is_regular_file(occupied));

    // Exercise the same atomic reservation used by UniqueTempFilePath, with
    // identical stems to force collisions without relying on clock timing.
    std::error_code error;
    const auto first =
        Luminumbra::TestSupport::detail::ReserveTempDirectory(root, "candidate", error);
    ASSERT_FALSE(error) << error.message();
    ASSERT_EQ(first, root / "candidate_1");
    ASSERT_TRUE(fs::is_directory(first));

    const auto second =
        Luminumbra::TestSupport::detail::ReserveTempDirectory(root, "candidate", error);
    ASSERT_FALSE(error) << error.message();
    EXPECT_EQ(second, root / "candidate_2");
    EXPECT_NE(first, second);
    EXPECT_NE(first, occupied);
    EXPECT_NE(second, occupied);
    EXPECT_TRUE(fs::is_directory(second));
    EXPECT_TRUE(fs::is_regular_file(occupied));

    std::ifstream blocker(occupied);
    ASSERT_TRUE(blocker.is_open());
    std::string contents;
    std::getline(blocker, contents);
    EXPECT_EQ(contents, "keep");
}

TEST(UniqueTempPath, ExhaustedDirectoryCandidatesRemainUntouched) {
    const ScopedTempFile workspace("luminumbra-temp-exhaustion-", ".unused");
    const auto root = workspace.Path().parent_path();
    // Fill the helper's entire bounded candidate set without relying on clocks.
    for (int attempt = 0; attempt < Luminumbra::TestSupport::detail::kTempPathAttempts; ++attempt) {
        ASSERT_TRUE(fs::create_directory(root / ("candidate_" + std::to_string(attempt))));
    }
    const auto marker = root / "candidate_0/retained";
    {
        std::ofstream output(marker);
        ASSERT_TRUE(output.is_open());
        output << "keep";
        ASSERT_TRUE(output.good());
    }

    std::error_code error;
    const auto reserved =
        Luminumbra::TestSupport::detail::ReserveTempDirectory(root, "candidate", error);
    EXPECT_TRUE(reserved.empty());
    EXPECT_EQ(error, std::make_error_code(std::errc::file_exists));
    for (int attempt = 0; attempt < Luminumbra::TestSupport::detail::kTempPathAttempts; ++attempt) {
        EXPECT_TRUE(fs::is_directory(root / ("candidate_" + std::to_string(attempt))));
    }
    std::ifstream input(marker);
    ASSERT_TRUE(input.is_open());
    std::string contents;
    std::getline(input, contents);
    EXPECT_EQ(contents, "keep");
}

TEST(UniqueTempPath, NonDirectoryParentRefusesWithoutRemovingTheOccupant) {
    const ScopedTempFile workspace("luminumbra-temp-parent-", ".unused");
    const auto parent = workspace.Path();
    {
        std::ofstream output(parent);
        ASSERT_TRUE(output.is_open());
        output << "keep";
        ASSERT_TRUE(output.good());
    }

    std::error_code error;
    const auto reserved =
        Luminumbra::TestSupport::detail::ReserveTempDirectory(parent, "candidate", error);
    EXPECT_TRUE(reserved.empty());
    EXPECT_TRUE(error);
    ASSERT_TRUE(fs::is_regular_file(parent));
    std::ifstream input(parent);
    ASSERT_TRUE(input.is_open());
    std::string contents;
    std::getline(input, contents);
    EXPECT_EQ(contents, "keep");
}

// Concurrent reservations of one prefix, the way overlapping test processes
// reserve their fixture roots, never share a directory. Failures are collected
// on the worker threads and asserted on the test thread.
TEST(UniqueTempPath, ConcurrentSamePrefixReservationsAreDisjoint) {
    constexpr int kThreads = 8;
    constexpr int kPerThread = 8;
    std::vector<std::vector<fs::path>> roots(kThreads);
    std::vector<std::string> failures(kThreads);
    {
        std::vector<std::thread> threads;
        for (int index = 0; index < kThreads; ++index) {
            threads.emplace_back([&, index] {
                try {
                    for (int count = 0; count < kPerThread; ++count) {
                        roots[index].push_back(Luminumbra::TestSupport::CreateUniqueTempDirectory(
                            "luminumbra-temp-concurrent-"));
                    }
                } catch (const std::exception& error) {
                    failures[index] = error.what();
                }
            });
        }
        for (auto& thread : threads)
            thread.join();
    }
    std::set<fs::path> distinct;
    for (int index = 0; index < kThreads; ++index) {
        EXPECT_TRUE(failures[index].empty()) << failures[index];
        EXPECT_EQ(roots[index].size(), static_cast<std::size_t>(kPerThread));
        for (const auto& root : roots[index]) {
            EXPECT_TRUE(fs::is_directory(root)) << root;
            distinct.insert(root);
        }
    }
    EXPECT_EQ(distinct.size(), static_cast<std::size_t>(kThreads * kPerThread));
    for (const auto& root : distinct) {
        std::error_code cleanup;
        fs::remove_all(root, cleanup);
    }
}

TEST(UniqueTempPath, CurrentProcessIdIsStableAndNonZero) {
    EXPECT_NE(Luminumbra::TestSupport::CurrentProcessId(), 0ULL);
    EXPECT_EQ(Luminumbra::TestSupport::CurrentProcessId(),
              Luminumbra::TestSupport::CurrentProcessId());
}
