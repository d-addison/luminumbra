#include <luminumbra/modules/AuthorityContributor.h>
#include <luminumbra/modules/ConfigRegistry.h>
#include <luminumbra/modules/ModuleRegistry.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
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

TEST(SdkConfigRegistration, RangedParamsRefuseInvalidValuesWithoutTakingThePosition) {
    using Range = ConfigRegistry::ParamRange;
    using Vector = ConfigRegistry::Vector;
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float infinity = std::numeric_limits<float>::infinity();
    ConfigRegistry registry;
    ASSERT_TRUE(registry.RegisterKey({0, "driver", Residency::Hashed, true}));
    const auto before = registry.SerializeCanonical();
    const Range range{-1.0f, 2.0f, "m/s"};

    for (const float value : {-1.5f, 2.5f, nan, infinity, -infinity}) {
        EXPECT_FALSE(registry.RegisterParam({0, 0, "speed", value}, range)) << value;
    }
    for (std::size_t component = 0; component < 3; ++component) {
        Vector value{0.0f, 0.0f, 0.0f};
        value[component] = 3.0f;
        EXPECT_FALSE(registry.RegisterParam({0, 0, "speed", value}, range)) << component;
        value[component] = nan;
        EXPECT_FALSE(registry.RegisterParam({0, 0, "speed", value}, range)) << component;
    }
    for (const Range& bad : {Range{2.0f, -1.0f, "m/s"},
                             Range{nan, 2.0f, "m/s"},
                             Range{-1.0f, nan, "m/s"},
                             Range{-infinity, 2.0f, "m/s"},
                             Range{-1.0f, infinity, "m/s"},
                             Range{-1.0f, 2.0f, "m per s"},
                             Range{-1.0f, 2.0f, "m\n"},
                             Range{-1.0f, 2.0f, std::string(33, 'm')}}) {
        EXPECT_FALSE(registry.RegisterParam({0, 0, "speed", 1.0f}, bad)) << bad.unit;
    }
    // A valid range does not bypass the position, owner and name checks.
    EXPECT_FALSE(registry.RegisterParam({0, 1, "speed", 1.0f}, range));
    EXPECT_FALSE(registry.RegisterParam({ConfigRegistry::kMaxParams, 0, "speed", 1.0f}, range));
    EXPECT_FALSE(registry.RegisterParam({0, 0, "a;b", 1.0f}, range));
    EXPECT_EQ(registry.SerializeCanonical(), before);
    EXPECT_FALSE(registry.FindParamRange(0));

    // Bounds are inclusive, and every refused position is still free.
    ASSERT_TRUE(registry.RegisterParam({0, 0, "speed", 2.0f}, range));
    ASSERT_TRUE(registry.RegisterParam({1, 0, "slowest", -1.0f}, range));
    ASSERT_TRUE(registry.RegisterParam({2, 0, "drift", Vector{-1.0f, 0.5f, 2.0f}}, range));
    ASSERT_TRUE(registry.RegisterParam({3, 0, "fixed", 4.0f}, {4.0f, 4.0f, ""}));
    const auto declared = registry.FindParamRange(0);
    ASSERT_TRUE(declared.has_value());
    if (declared) {
        EXPECT_EQ(declared->minimum, range.minimum);
        EXPECT_EQ(declared->maximum, range.maximum);
        EXPECT_EQ(declared->unit, range.unit);
    }
    // A collision keeps the first registration's range.
    EXPECT_FALSE(registry.RegisterParam({0, 0, "other", 5.0f}, {0.0f, 9.0f, "s"}));
    const auto kept = registry.FindParamRange(0);
    ASSERT_TRUE(kept.has_value());
    if (kept) {
        EXPECT_EQ(kept->unit, "m/s");
    }
}

TEST(SdkConfigRegistration, RangesNeverChangeCanonicalBytesOrUnrangedParams) {
    ConfigRegistry plain;
    ConfigRegistry ranged;
    for (auto* registry : {&plain, &ranged}) {
        ASSERT_TRUE(registry->RegisterKey({0, "driver", Residency::Hashed, true}));
    }
    ASSERT_TRUE(plain.RegisterParam({0, 0, "speed", 1.5f}));
    ASSERT_TRUE(ranged.RegisterParam({0, 0, "speed", 1.5f}, {0.0f, 2.0f, "m/s"}));
    EXPECT_EQ(ranged.SerializeCanonical(), "config:v1:driver:en=1;speed=1.5;");
    EXPECT_EQ(ranged.SerializeCanonical(), plain.SerializeCanonical());
    EXPECT_EQ(ranged.ComputeSubHash(), plain.ComputeSubHash());
    EXPECT_FALSE(plain.FindParamRange(0));
    // Hosts that declare no range keep the original acceptance rules.
    EXPECT_TRUE(plain.RegisterParam({1, 0, "raw", std::numeric_limits<float>::quiet_NaN()}));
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
