#include "core/EngineVersion.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint32_t kRevision = 7;

struct ScanResult {
    bool requested = false;
    std::string output;
};

// Runs the early scan over `arguments` (argv[0] is supplied) and captures what it prints.
ScanResult RunEarlyScan(const std::vector<std::string>& arguments) {
    std::vector<std::string> storage;
    storage.emplace_back("luminumbra_app");
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (std::string& argument : storage) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    ScanResult result;
    testing::internal::CaptureStdout();
    result.requested = luminumbra::core::PrintEngineVersionIfRequested(
        static_cast<int>(storage.size()), argv.data(), kRevision);
    result.output = testing::internal::GetCapturedStdout();
    return result;
}

} // namespace

TEST(EngineVersionEarlyScan, VersionAloneIsPrinted) {
    const ScanResult result = RunEarlyScan({"--version"});
    EXPECT_TRUE(result.requested);
    EXPECT_NE(result.output.find(std::string(luminumbra::core::kEngineVersionString)),
              std::string::npos);
    EXPECT_NE(result.output.find("authority_rules_revision=7"), std::string::npos);
}

TEST(EngineVersionEarlyScan, VersionJsonAloneIsPrinted) {
    const ScanResult result = RunEarlyScan({"--version-json"});
    EXPECT_TRUE(result.requested);
    EXPECT_EQ(result.output.rfind("{\"version\":\"", 0), 0U);
    EXPECT_NE(result.output.find("\"authority_rules_revision\":7}"), std::string::npos);
}

TEST(EngineVersionEarlyScan, VersionAfterFlagOnlyOptionsIsPrinted) {
    EXPECT_TRUE(RunEarlyScan({"--headless", "--version"}).requested);
    EXPECT_TRUE(RunEarlyScan({"--smoke", "--version-json"}).requested);
    EXPECT_TRUE(RunEarlyScan({"--hidden-window", "--no-audio", "--version"}).requested);
}

TEST(EngineVersionEarlyScan, VersionFlagIsNotTakenFromAnOptionValueSlot) {
    // `--seed --version` runs the server with the seed text `--version`.
    for (const char* option : {"--seed", "--root", "--scenario", "--temporal-site", "--ticks"}) {
        for (const char* flag : {"--version", "--version-json"}) {
            SCOPED_TRACE(std::string(option) + " " + flag);
            const ScanResult result = RunEarlyScan({option, flag});
            EXPECT_FALSE(result.requested);
            EXPECT_TRUE(result.output.empty());
        }
    }
}

TEST(EngineVersionEarlyScan, VersionAfterAnOptionAndItsValueIsPrinted) {
    EXPECT_TRUE(RunEarlyScan({"--seed", "meadow", "--version"}).requested);
    EXPECT_TRUE(RunEarlyScan({"--root", "data", "--smoke", "--version-json"}).requested);
    EXPECT_TRUE(RunEarlyScan({"--seed", "--version", "--version"}).requested);
}

TEST(EngineVersionEarlyScan, VersionBeforeAnOptionIsPrinted) {
    EXPECT_TRUE(RunEarlyScan({"--version", "--seed"}).requested);
}

TEST(EngineVersionEarlyScan, AssignmentSpellingHasNoValueSlot) {
    EXPECT_TRUE(RunEarlyScan({"--seed=meadow", "--version"}).requested);
    EXPECT_FALSE(RunEarlyScan({"--seed=--version"}).requested);
}

TEST(EngineVersionEarlyScan, OptionWithoutAValueEndsTheScan) {
    EXPECT_FALSE(RunEarlyScan({"--seed"}).requested);
    EXPECT_FALSE(RunEarlyScan({}).requested);
}

TEST(EngineVersionEarlyScan, ValueOptionTableIsOrderedAndLeavesVersionFlagsAlone) {
    const auto& table = luminumbra::core::kEarlyScanValueOptions;
    EXPECT_TRUE(std::adjacent_find(table.begin(), table.end(), [](auto left, auto right) {
                    return !(left < right);
                }) == table.end());
    for (const std::string_view option : table) {
        EXPECT_EQ(option.rfind("--", 0), 0U) << option;
        EXPECT_NE(option, "--version");
        EXPECT_NE(option, "--version-json");
        EXPECT_TRUE(luminumbra::core::IsEarlyScanValueOption(option)) << option;
    }
    EXPECT_FALSE(luminumbra::core::IsEarlyScanValueOption("--headless"));
    EXPECT_TRUE(luminumbra::core::IsEarlyScanValueOption("--seed"));
}
