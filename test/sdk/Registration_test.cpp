#include <luminumbra/modules/AuthorityContributor.h>
#include <luminumbra/modules/ConfigRegistry.h>
#include <luminumbra/modules/ModuleRegistry.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace {
using Luminumbra::ConfigRegistry;
using Residency = ConfigRegistry::Residency;

TEST(SdkConfigRegistration, FixedSparsePositionsDetermineKeyAndOwnedParamOrder) {
    const std::array keys{ConfigRegistry::Key{31, "alpha", Residency::Hashed, true},
                          ConfigRegistry::Key{4, "zeta", Residency::Hashed, true},
                          ConfigRegistry::Key{2, "off", Residency::Hashed, false},
                          ConfigRegistry::Key{0, "display", Residency::Excluded, true}};
    const std::array params{
        ConfigRegistry::Param{63, 4, "bias", ConfigRegistry::Vector{1.0f, -2.0f, 0.5f}},
        ConfigRegistry::Param{1, 31, "gain", 7.0f},
        ConfigRegistry::Param{19, 4, "gain", 0.2f},
        ConfigRegistry::Param{0, 0, "size", 8.0f}};
    std::array<std::size_t, 4> order{0, 1, 2, 3};
    do {
        ConfigRegistry registry;
        for (const auto index : order) {
            ASSERT_TRUE(registry.RegisterKey(keys[index]));
        }
        for (const auto index : order) {
            ASSERT_TRUE(registry.RegisterParam(params[index]));
        }
        EXPECT_EQ(registry.SerializeCanonical(),
                  "config:v1:zeta:en=1;gain=0.20000000298023224;bias=1,-2,0.5;alpha:en=1;gain=7;");
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST(SdkConfigRegistration, CollisionsAndInvalidBindingsLeavePositionsAvailable) {
    ConfigRegistry registry;
    ASSERT_TRUE(registry.RegisterKey({0, "display", Residency::Excluded, true}));
    ASSERT_TRUE(registry.RegisterKey({1, "disabled", Residency::Hashed, false}));
    EXPECT_FALSE(registry.RegisterKey({0, "driver", Residency::Hashed, true}));
    EXPECT_FALSE(registry.RegisterKey({1, "driver", Residency::Hashed, true}));
    EXPECT_FALSE(registry.RegisterKey({2, "disabled", Residency::Hashed, true}));
    EXPECT_FALSE(registry.RegisterKey({32, "driver", Residency::Hashed, true}));
    EXPECT_FALSE(registry.RegisterKey({2, "driver:en", Residency::Hashed, true}));
    EXPECT_FALSE(registry.RegisterParam({0, 2, "speed", 3.0f}));
    EXPECT_TRUE(registry.SerializeCanonical().empty());
    ASSERT_TRUE(registry.RegisterKey({2, "driver", Residency::Hashed, true}));
    ASSERT_TRUE(registry.RegisterParam({0, 2, "speed", 3.0f}));
    const auto before = registry.SerializeCanonical();
    EXPECT_FALSE(registry.RegisterParam({0, 0, "color", 4.0f}));
    EXPECT_FALSE(registry.RegisterParam({1, 2, "speed", 5.0f}));
    EXPECT_FALSE(registry.RegisterParam({64, 2, "limit", 6.0f}));
    EXPECT_FALSE(registry.RegisterParam({1, 2, "a;b", 7.0f}));
    EXPECT_EQ(registry.SerializeCanonical(), before);
    ASSERT_TRUE(registry.RegisterParam({1, 2, "limit", 8.0f}));
    EXPECT_EQ(registry.SerializeCanonical(), "config:v1:driver:en=1;speed=3;limit=8;");
}

class SdkCounterContributor final : public Luminumbra::IAuthorityMetadataContributor<std::string> {
public:
    std::string_view contributor_id() const noexcept override {
        return "sample:counter";
    }
    std::string_view canonical_state() const noexcept override {
        return state;
    }
    void WriteMetadata(std::string& output) const override {
        ++writes;
        output = state;
    }
    bool PrepareRestore(const std::string& input, std::string& error) override {
        ++prepares;
        if (input.size() != 1) {
            error = "invalid counter";
            return false;
        }
        staged = input;
        return true;
    }
    void CommitRestore() noexcept override {
        ++commits;
        state.swap(staged);
    }

    std::string state = "A";
    std::string staged;
    mutable unsigned writes = 0;
    unsigned prepares = 0;
    unsigned commits = 0;
};

TEST(SdkAuthorityRegistration, ExactLiveModuleRequiredBeforeCallbacksAndRoundTrip) {
    constexpr std::array<std::string_view, 1> required{"counter.v1"};
    constexpr std::array<std::string_view, 2> incompatible{"counter.v1", "counter.v2"};
    SdkCounterContributor counter;
    Luminumbra::AuthorityContributorRegistry<std::string> registry;
    Luminumbra::ModuleRegistry modules;
    ASSERT_TRUE(registry.RegisterMetadata(counter, "counter.v1"));
    EXPECT_FALSE(registry.Register(counter));
    ASSERT_EQ(modules.register_module({"counter.v1", {}, {}}), Luminumbra::ModuleResult::Ok);
    std::string saved = "unchanged";
    std::string error;
    EXPECT_FALSE(registry.WriteMetadata(modules, required, saved));
    ASSERT_EQ(modules.startup(), Luminumbra::ModuleResult::Ok);
    EXPECT_FALSE(registry.WriteMetadata(modules, incompatible, saved));
    EXPECT_FALSE(registry.RestoreMetadata(modules, incompatible, saved, error));
    EXPECT_EQ(saved, "unchanged");
    EXPECT_EQ(counter.writes, 0u);
    EXPECT_EQ(counter.prepares, 0u);
    EXPECT_EQ(counter.commits, 0u);

    ASSERT_TRUE(registry.WriteMetadata(modules, required, saved));
    EXPECT_EQ(saved, "A");
    EXPECT_EQ(counter.ComputeHash(), "af63fc4c860222ec");
    const auto before = registry.SerializeCanonicalState();
    EXPECT_FALSE(before.empty());
    counter.state = "B";
    EXPECT_NE(registry.SerializeCanonicalState(), before);
    EXPECT_FALSE(registry.RestoreMetadata(modules, required, "invalid", error));
    EXPECT_EQ(counter.state, "B");
    EXPECT_EQ(counter.commits, 0u);
    ASSERT_TRUE(registry.RestoreMetadata(modules, required, saved, error));
    EXPECT_EQ(counter.commits, 1u);
    EXPECT_EQ(registry.LegacyCanonicalState(modules, required, "sample:counter"), "A");
    EXPECT_EQ(registry.SerializeCanonicalState(), before);
}
} // namespace
