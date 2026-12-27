// The mask filter table read from a synthetic voices.json: the numbers are made up here.
#include "audio/VoiceMaskFilter.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
using Json = nlohmann::json;

namespace {

Json Voices(const Json& filters) {
    Json voice = {{"id", "va"}, {"channels", {"c0"}}, {"masks", {"m1", "m2"}}};
    if (!filters.is_null())
        voice["mask_filters"] = filters;
    return {{"schema", kVoiceSetSchema},
            {"voices", {voice, {{"id", "vb"}, {"channels", {"c0"}}, {"masks", Json::array()}}}}};
}

Json Entry(double ratio, double hz, double gain) {
    return {{"pitch_ratio", ratio}, {"lowpass_hz", hz}, {"gain_db", gain}};
}

} // namespace

TEST(VoiceMaskFilters, AFilterIsFoundByVoiceAndMaskAndAVoiceWithoutFiltersIsFine) {
    const auto parsed = ParseVoiceMaskFilters(Voices({{"m1", Entry(0.9, 2500, -4)}}).dump());
    ASSERT_TRUE(parsed.filters.has_value()) << parsed.error;
    const VoiceMaskFilter* found = parsed.filters->Find("va", "m1");
    ASSERT_NE(found, nullptr);
    EXPECT_FLOAT_EQ(found->pitch_ratio, 0.9f);
    EXPECT_FLOAT_EQ(found->lowpass_hz, 2500.0f);
    EXPECT_FLOAT_EQ(found->gain_db, -4.0f);
    EXPECT_EQ(parsed.filters->Find("va", "m2"), nullptr); // Declared, no filter.
    EXPECT_EQ(parsed.filters->Find("vb", "m1"), nullptr); // Another voice.
    EXPECT_EQ(parsed.filters->Count(), 1u);

    const auto none = ParseVoiceMaskFilters(Voices(Json()).dump());
    ASSERT_TRUE(none.filters.has_value()) << none.error;
    EXPECT_EQ(none.filters->Count(), 0u);
}

TEST(VoiceMaskFilters, TheLimitsThemselvesAreAcceptedAndAnythingPastThemIsRefused) {
    for (const double ratio : {0.5, 2.0})
        for (const double hz : {200.0, 20000.0})
            for (const double gain : {-24.0, 12.0})
                EXPECT_TRUE(ParseVoiceMaskFilters(Voices({{"m1", Entry(ratio, hz, gain)}}).dump())
                                .filters.has_value());
    const std::vector<Json> bad = {Entry(0.49, 2500, 0),
                                   Entry(2.01, 2500, 0),
                                   Entry(1, 199, 0),
                                   Entry(1, 20001, 0),
                                   Entry(1, 2500, -24.1),
                                   Entry(1, 2500, 12.1)};
    for (const Json& entry : bad) {
        const auto parsed = ParseVoiceMaskFilters(Voices({{"m1", entry}}).dump());
        EXPECT_FALSE(parsed.filters.has_value()) << entry.dump();
        EXPECT_NE(parsed.error.find("limits"), std::string::npos) << parsed.error;
    }
}

TEST(VoiceMaskFilters, ABadShapeIsRefusedWithAReason) {
    struct Row {
        std::string text;
        std::string reason;
    };
    Json wrong_schema = Voices({{"m1", Entry(1, 2500, 0)}});
    wrong_schema["schema"] = "other";
    Json text_ratio = Entry(1, 2500, 0);
    text_ratio["pitch_ratio"] = "1";
    Json bool_ratio = Entry(1, 2500, 0);
    bool_ratio["pitch_ratio"] = true;
    Json extra = Entry(1, 2500, 0);
    extra["q"] = 1;
    Json missing = Entry(1, 2500, 0);
    missing.erase("gain_db");
    const std::vector<Row> rows = {
        {wrong_schema.dump(), "schema"},
        {Voices({{"zz", Entry(1, 2500, 0)}}).dump(), "does not declare"},
        {Voices({{"m1", text_ratio}}).dump(), "not a number"},
        {Voices({{"m1", bool_ratio}}).dump(), "not a number"},
        {Voices({{"m1", extra}}).dump(), "three"},
        {Voices({{"m1", missing}}).dump(), "three"},
        {Voices({{"m1", 5}}).dump(), "does not declare"},
        {Voices(Json::array()).dump(), "mask_filters"},
        {"{not json", "JSON"},
        {"[]", "JSON"},
    };
    for (const Row& row : rows) {
        const auto parsed = ParseVoiceMaskFilters(row.text);
        EXPECT_FALSE(parsed.filters.has_value()) << row.text;
        EXPECT_NE(parsed.error.find(row.reason), std::string::npos)
            << row.text << " -> " << parsed.error;
    }
}

TEST(VoiceMaskFilters, AFileOverTheSizeLimitIsRefusedUnread) {
    const auto parsed = ParseVoiceMaskFilters(std::string(kVoiceSetMaxBytes + 1, ' '));
    EXPECT_FALSE(parsed.filters.has_value());
    EXPECT_NE(parsed.error.find("too large"), std::string::npos);
}
