#include "FailureReport.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
namespace fs = std::filesystem;
using Luminumbra::Viewport::CanWriteFailureReport;

class FailureReportTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::error_code error;
        const auto temporary = fs::temp_directory_path(error);
        ASSERT_FALSE(error);
#ifdef _WIN32
        const auto pid = _getpid();
#else
        const auto pid = getpid();
#endif
        const auto candidate = temporary / ("failure-report-" + std::to_string(pid) + "-" +
                                            std::to_string(Counter().fetch_add(1)));
        ASSERT_TRUE(fs::create_directory(candidate, error));
        ASSERT_FALSE(error);
        root = candidate;
        touched.push_back(root);
        parent = root / "parent";
        touched.push_back(parent);
        ASSERT_TRUE(fs::create_directory(parent, error));
        ASSERT_FALSE(error);
        output = parent / "out";
        touched.push_back(output);
        ASSERT_TRUE(fs::create_directory(output, error));
        ASSERT_FALSE(error);
    }

    void TearDown() override {
        std::error_code error;
        // Restore parents before children so inaccessible descendants become reachable.
        for (const auto& path : touched) {
            fs::permissions(path, fs::perms::owner_all, error);
        }
        if (!root.empty()) {
            fs::remove_all(root, error);
            EXPECT_FALSE(error);
        }
    }

    bool MakeRegularFile(const fs::path& path) {
        touched.push_back(path);
        std::ofstream stream(path);
        stream.close();
        return stream.good();
    }

    fs::path root;
    fs::path parent;
    fs::path output;

private:
    static std::atomic<unsigned>& Counter() {
        static std::atomic<unsigned> counter{0};
        return counter;
    }

    std::vector<fs::path> touched;
};

TEST_F(FailureReportTest, MissingOutputDirectoryIsRefused) {
    EXPECT_FALSE(CanWriteFailureReport(root / "missing"));
}

TEST_F(FailureReportTest, RegularFileAsOutputIsRefused) {
    const auto file = root / "file";
    ASSERT_TRUE(MakeRegularFile(file));
    EXPECT_FALSE(CanWriteFailureReport(file));
}

TEST_F(FailureReportTest, ExistingFailureReportIsRefused) {
    ASSERT_TRUE(MakeRegularFile(output / "failure.json"));
    EXPECT_FALSE(CanWriteFailureReport(output));
}

TEST_F(FailureReportTest, WritableEmptyDirectoryIsAccepted) {
    EXPECT_TRUE(CanWriteFailureReport(output));
}

#ifndef _WIN32
TEST_F(FailureReportTest, InaccessibleOutputDirectoryIsRefusedWithoutThrowing) {
    if (geteuid() == 0) {
        GTEST_SKIP() << "Root bypasses directory permissions";
    }
    std::error_code error;
    fs::permissions(parent, fs::perms::none, error);
    ASSERT_FALSE(error);
    const auto probe = fs::status(output, error);
    (void)probe;
    if (!error) {
        fs::permissions(parent, fs::perms::owner_all, error);
        ASSERT_FALSE(error);
        GTEST_SKIP() << "Directory permissions are not enforced";
    }
    ASSERT_EQ(error, std::errc::permission_denied);
    bool accepted = true;
    EXPECT_NO_THROW(accepted = CanWriteFailureReport(output));
    EXPECT_FALSE(accepted);
}

TEST_F(FailureReportTest, InaccessibleReportDirectoryIsRefusedWithoutThrowing) {
    if (geteuid() == 0) {
        GTEST_SKIP() << "Root bypasses directory permissions";
    }
    std::error_code error;
    fs::permissions(output, fs::perms::none, error);
    ASSERT_FALSE(error);
    EXPECT_TRUE(fs::is_directory(fs::status(output, error)));
    ASSERT_FALSE(error);
    const auto probe = fs::status(output / "failure.json", error);
    (void)probe;
    if (!error || error == std::errc::no_such_file_or_directory) {
        fs::permissions(output, fs::perms::owner_all, error);
        ASSERT_FALSE(error);
        GTEST_SKIP() << "Directory permissions are not enforced";
    }
    ASSERT_EQ(error, std::errc::permission_denied);
    bool accepted = true;
    EXPECT_NO_THROW(accepted = CanWriteFailureReport(output));
    EXPECT_FALSE(accepted);
}

TEST_F(FailureReportTest, SymlinkLoopAsOutputIsRefusedWithoutThrowing) {
    std::error_code error;
    const auto loop = root / "loop";
    fs::create_symlink("loop", loop, error);
    ASSERT_FALSE(error);
    bool accepted = true;
    EXPECT_NO_THROW(accepted = CanWriteFailureReport(loop));
    EXPECT_FALSE(accepted);
}

TEST_F(FailureReportTest, SymlinkLoopAsPathComponentIsRefusedWithoutThrowing) {
    std::error_code error;
    fs::create_symlink("loop", root / "loop", error);
    ASSERT_FALSE(error);
    bool accepted = true;
    EXPECT_NO_THROW(accepted = CanWriteFailureReport(root / "loop" / "out"));
    EXPECT_FALSE(accepted);
}

TEST_F(FailureReportTest, DanglingSymlinkAsOutputIsRefused) {
    std::error_code error;
    const auto dangling = root / "dangling";
    fs::create_symlink("missing", dangling, error);
    ASSERT_FALSE(error);
    EXPECT_FALSE(CanWriteFailureReport(dangling));
}
#endif
} // namespace
