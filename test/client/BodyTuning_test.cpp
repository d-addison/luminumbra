#include "app/BodyTuning.h"
#include "debug/DeveloperConsole.h"

#include <gtest/gtest.h>

namespace {
namespace app = Luminumbra::Client::App;
namespace debug = Luminumbra::Client::Debug;
namespace body = luminumbra::body;
using Preset = body::BipedPreset;

TEST(BodyTuning, PlayerState) {
    app::BodyTuning tuning;
    int draws = 0;
    bool available = false;
    app::DeveloperWidgetServices services;
    services["player.state"] = tuning.Widget([&] { return debug::Availability{available, {}}; },
                                             [&](debug::DeveloperFrameAdapter&) { ++draws; });
    auto definitions = app::RegisterDeveloperWidgets(services);
    auto found = std::ranges::find(definitions, "player.state", &debug::WidgetDef::id);
    ASSERT_NE(found, definitions.end());
    EXPECT_FALSE(found->available().available);
    available = true;
    EXPECT_TRUE(found->available().available);
    EXPECT_FALSE(found->default_visible);
    debug::DeveloperFrameAdapter frame;
    frame.draw = [&](const auto& panel, const auto& draw) {
        EXPECT_EQ(panel.id, "player.state");
        draw(frame);
    };
    found->draw(frame);
    EXPECT_EQ(draws, 1);
    EXPECT_EQ(tuning.session(), nullptr);
    EXPECT_EQ(tuning.Inspect(), "Body tuning off");
    tuning.Start(Preset::Balanced, 17, true);
    const auto before = tuning.session()->epochs().current().profile;
    EXPECT_EQ(before->policy.assist_max_ppm, 250000);
    EXPECT_FALSE(tuning.RequestThirdPerson());
    auto text = tuning.Inspect();
    EXPECT_NE(text.find("Rejected third person override by server policy"), std::string::npos);
    EXPECT_NE(text.find("Third person off (server)"), std::string::npos) << text;
    EXPECT_EQ(text.find("Third person on"), std::string::npos);
    EXPECT_NE(text.find("assist_max_ppm 250000 (server)"), std::string::npos);
    EXPECT_NE(text.find("walk 15000 sprint 9000 mdeg/tick"), std::string::npos);
    EXPECT_NE(text.find("Restart required for rig, shape, state layout or module changes"),
              std::string::npos);
    EXPECT_FALSE(tuning.Stage(1, {0, 1}));
    EXPECT_NE(tuning.Inspect().find("1 to 120 ticks"), std::string::npos);
    ASSERT_TRUE(tuning.Stage(2, {3, 4000}));
    EXPECT_NE(tuning.Inspect().find("Staged for tick 2"), std::string::npos);
    EXPECT_NE(tuning.Inspect().find("use_ticks 6 (neutral revision 1)"), std::string::npos);
    EXPECT_EQ(tuning.session()->epochs().current().profile, before);
    body::IntentCapture capture({body::BodyKind::Avatar, 1, 1}, 1, 1);
    body::PollInput poll;
    poll.axes[1] = body::kAxisMax;
    poll.pace = UINT16_MAX;
    body::BodyEdge use;
    use.verb_namespace = body::verbs::kHandling;
    use.verb = body::verbs::kUse;
    poll.edges = {use, use};
    EXPECT_EQ(capture.Capture(poll).accepted, 2u);
    bool contact = false;
    for (const auto& input : capture.Seal(1, 32).commands) {
        ASSERT_TRUE(tuning.Step(input)) << tuning.Inspect();
        text = tuning.Inspect();
        if (input.tick == 1) {
            EXPECT_NE(text.find("Edge 2 ticks 1 through 6"), std::string::npos);
            EXPECT_NE(text.find("Path mm"), std::string::npos);
            EXPECT_NE(text.find("Casts attempted"), std::string::npos);
        }
        if (input.tick == 2) {
            EXPECT_NE(text.find("use_ticks 3 (neutral revision 2)"), std::string::npos);
            EXPECT_NE(text.find("walk 4000 sprint 4000 mdeg/tick"), std::string::npos);
            EXPECT_NE(text.find("Use window 2/6 ticks (revision 1)"), std::string::npos);
            EXPECT_NE(text.find("profile changed"), std::string::npos);
            EXPECT_NE(text.find("stamina 9900"), std::string::npos);
        }
        contact |= text.find("Role ") != std::string::npos;
    }
    EXPECT_TRUE(contact);
    const auto result = tuning.session()->digest();
    ASSERT_TRUE(tuning.ReplayRecording(Preset::Balanced)) << tuning.Inspect();
    EXPECT_EQ(tuning.session()->digest(), result);
    ASSERT_TRUE(tuning.ReplayRecording(Preset::Milsim)) << tuning.Inspect();
    EXPECT_NE(tuning.Inspect().find("assist_max_ppm 0 (server)"), std::string::npos);
    EXPECT_NE(tuning.Inspect().find("motion.milsim"), std::string::npos);
    tuning.Stop();
    EXPECT_EQ(tuning.session(), nullptr);
}

TEST(BodyTuning, RecorderOff) {
    app::BodyTuning on;
    app::BodyTuning off;
    on.Start(Preset::Agile, 41, true);
    off.Start(Preset::Agile, 41, false);
    body::IntentCapture capture({body::BodyKind::Avatar, 1, 1}, 1, 1);
    for (const auto& input : capture.Seal(1, 5).commands) {
        ASSERT_TRUE(on.Step(input));
        ASSERT_TRUE(off.Step(input));
        std::vector<std::uint8_t> a, b;
        ASSERT_TRUE(body::EncodeState(on.session()->last().step.published.at(0).state, a).ok());
        ASSERT_TRUE(body::EncodeState(off.session()->last().step.published.at(0).state, b).ok());
        EXPECT_EQ(a, b);
    }
    EXPECT_TRUE(off.session()->trace().frames.empty());
    EXPECT_EQ(on.session()->trace().frames.size(), 5u);
    EXPECT_EQ(on.session()->digest(), off.session()->digest());
}
} // namespace
