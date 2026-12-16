#pragma once

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <set>
#include <span>
#include <string>

namespace Luminumbra::TestSupport {

// Run one filtered case with --gtest_output=xml:run.xml. Keep the unencoded
// planes beside the XML. Ordinary CTest runs still exercise every assertion.
class MigrationCapture {
public:
    MigrationCapture(const std::string& renderer, const std::string& driver) {
        testing::Test::RecordProperty("renderer", renderer);
        testing::Test::RecordProperty("driver", driver);
        const std::string output = GTEST_FLAG_GET(output);
        if (output.starts_with("xml:") && output.size() > 4 &&
            std::filesystem::path(output.substr(4)).has_filename())
            directory_ = output.substr(4) + ".planes";
    }

    void plane(const std::string& label,
               unsigned width,
               unsigned height,
               const std::string& format,
               std::size_t stride,
               std::span<const std::byte> bytes,
               unsigned layer = 0,
               unsigned mip = 0) {
        ASSERT_TRUE(labels_.insert(label).second) << label;
        ASSERT_NE(width, 0u);
        ASSERT_NE(height, 0u);
        ASSERT_FALSE(bytes.empty());
        ASSERT_EQ(bytes.size() % height, 0u);
        ASSERT_EQ(bytes.size() / height, stride);
        testing::Test::RecordProperty("plane." + label,
                                      std::to_string(width) + " " + std::to_string(height) + " " +
                                          format + " " + std::to_string(layer) + " " +
                                          std::to_string(mip) + " " + std::to_string(stride));
        if (directory_.empty())
            return;
        std::filesystem::create_directories(directory_);
        std::ofstream file(directory_ / (label + ".bin"), std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        file.close();
        ASSERT_TRUE(file) << label;
    }

    void
    finish(unsigned draws, unsigned dispatches, const std::string& exit_state, unsigned errors) {
        EXPECT_FALSE(labels_.empty());
        EXPECT_TRUE(draws || dispatches);
        EXPECT_EQ(errors, 0u);
        testing::Test::RecordProperty("draws", std::to_string(draws));
        testing::Test::RecordProperty("dispatches", std::to_string(dispatches));
        testing::Test::RecordProperty("exit_state", exit_state);
        testing::Test::RecordProperty("errors", std::to_string(errors));
    }

private:
    std::filesystem::path directory_;
    std::set<std::string> labels_;
};

} // namespace Luminumbra::TestSupport
