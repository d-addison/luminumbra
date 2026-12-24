#include "platform/CloudSync.h"
#include "platform/PlatformSession.h"

#include <gtest/gtest.h>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace Luminumbra::Client::Platform;

class FakePlatform final : public PlatformServices {
public:
    bool online = true;
    bool accept_presence = true;
    bool fail_reads = false;
    bool fail_writes = false;
    bool accept_achievements = true;
    bool accept_stores = true;
    int polls = 0;
    int stores = 0;
    std::vector<std::string> achievements;
    std::vector<Presence> presences;
    std::map<std::string, CloudBytes, std::less<>> files;

    std::string_view name() const override {
        return "fake";
    }
    bool available() const override {
        return online;
    }
    void poll() override {
        ++polls;
    }
    bool set_presence(Presence presence) override {
        presences.push_back(presence);
        return accept_presence;
    }
    bool create_lobby(std::uint32_t, std::string_view) override {
        return false;
    }
    std::optional<Lobby> lobby() const override {
        return std::nullopt;
    }
    void leave_lobby() override {}
    bool show_invite_dialog() override {
        return false;
    }
    std::optional<JoinRequest> take_join_request() override {
        return std::nullopt;
    }
    bool unlock_achievement(std::string_view id) override {
        if (accept_achievements)
            achievements.emplace_back(id);
        return accept_achievements;
    }
    bool set_stat(std::string_view, std::int64_t) override {
        return false;
    }
    bool store_stats() override {
        ++stores;
        return accept_stores;
    }
    bool cloud_enabled() const override {
        return true;
    }
    CloudFile read_cloud_file(std::string_view file) override {
        if (fail_reads)
            return {};
        const auto found = files.find(file);
        if (found == files.end())
            return {CloudFile::Status::Missing, {}};
        return {CloudFile::Status::Found, found->second};
    }
    bool write_cloud_file(std::string_view file, const CloudBytes& bytes) override {
        if (fail_writes)
            return false;
        files[std::string(file)] = bytes;
        return true;
    }
};

const CloudBytes kOld{1};
const CloudBytes kLocal{2};
const CloudBytes kCloud{3};

TEST(PlatformServices, TheDefaultBuildHasNoPlatformAndRefusesEverything) {
    const auto services = CreatePlatformServices();
    EXPECT_EQ(services->name(), "none");
    EXPECT_FALSE(services->available());
    EXPECT_FALSE(services->set_presence(Presence::InWorld));
    EXPECT_FALSE(services->create_lobby(4, "address"));
    EXPECT_FALSE(services->lobby());
    EXPECT_FALSE(services->show_invite_dialog());
    EXPECT_FALSE(services->take_join_request());
    EXPECT_FALSE(services->unlock_achievement("first_night"));
    EXPECT_FALSE(services->set_stat("nights", 1));
    EXPECT_FALSE(services->store_stats());
    EXPECT_FALSE(services->cloud_enabled());
    EXPECT_FALSE(services->write_cloud_file("world", kLocal));
    EXPECT_EQ(SyncCloudFile(*services, "world", kLocal, kOld).action, CloudSyncAction::Unavailable);
}

TEST(PlatformSession, PresenceIsSentOncePerChangeAndPolledEveryFrame) {
    auto owned = std::make_unique<FakePlatform>();
    auto& platform = *owned;
    PlatformSession session(std::move(owned));
    for (const auto state : {GameState::SPLASH,
                             GameState::MAIN_MENU,
                             GameState::SETTINGS,
                             GameState::WORLD_LOADING,
                             GameState::IN_GAME,
                             GameState::IN_GAME,
                             GameState::EXITING})
        session.update(state);
    EXPECT_EQ(platform.polls, 7);
    EXPECT_EQ(platform.presences,
              (std::vector{Presence::InMenus, Presence::LoadingWorld, Presence::InWorld}));
}

TEST(PlatformSession, PresenceIsRetriedAfterARefusalAndAfterAReconnect) {
    auto owned = std::make_unique<FakePlatform>();
    auto& platform = *owned;
    PlatformSession session(std::move(owned));
    platform.accept_presence = false;
    session.update(GameState::IN_GAME);
    platform.accept_presence = true;
    session.update(GameState::IN_GAME);
    session.update(GameState::IN_GAME);
    EXPECT_EQ(platform.presences.size(), 2u);
    platform.online = false;
    session.update(GameState::IN_GAME);
    EXPECT_EQ(platform.presences.size(), 2u);
    platform.online = true;
    session.update(GameState::IN_GAME);
    EXPECT_EQ(platform.presences.size(), 3u);
}

TEST(PlatformSession, ACompletedObjectiveUnlocksItsAchievementOnceAndRetriesRefusals) {
    auto owned = std::make_unique<FakePlatform>();
    auto& platform = *owned;
    PlatformSession session(std::move(owned));
    const auto objectives = luminumbra::game::DefaultObjectives(7);
    luminumbra::game::PhotoCodex codex;
    session.report_objectives(objectives, codex);
    EXPECT_TRUE(platform.achievements.empty());
    EXPECT_EQ(platform.stores, 0);

    codex.Record(7, 0.1f); // Completes only "Photograph your first creature".
    platform.online = false;
    session.report_objectives(objectives, codex);
    platform.online = true;
    platform.accept_achievements = false;
    session.report_objectives(objectives, codex);
    EXPECT_TRUE(platform.achievements.empty());
    EXPECT_EQ(platform.stores, 0);

    platform.accept_achievements = true;
    platform.accept_stores = false;
    session.report_objectives(objectives, codex);
    platform.accept_stores = true;
    session.report_objectives(objectives, codex);
    session.report_objectives(objectives, codex);
    EXPECT_EQ(platform.achievements, std::vector<std::string>{"photo_objective_0"});
    EXPECT_EQ(platform.stores, 2);
}

TEST(CloudSync, OnlyTheSideThatChangedIsReplaced) {
    FakePlatform platform;
    EXPECT_EQ(SyncCloudFile(platform, "w", kLocal, {}).action, CloudSyncAction::Uploaded);
    EXPECT_EQ(platform.files.at("w"), kLocal);
    EXPECT_EQ(SyncCloudFile(platform, "w", kLocal, kLocal).action, CloudSyncAction::UpToDate);

    platform.files["w"] = kOld;
    EXPECT_EQ(SyncCloudFile(platform, "w", kLocal, kOld).action, CloudSyncAction::Uploaded);
    EXPECT_EQ(platform.files.at("w"), kLocal);

    platform.files["w"] = kCloud;
    const auto download = SyncCloudFile(platform, "w", kOld, kOld);
    EXPECT_EQ(download.action, CloudSyncAction::Download);
    EXPECT_EQ(download.cloud, kCloud);
}

TEST(CloudSync, AConflictTouchesNeitherCopy) {
    for (const auto& last_synced : {std::optional<CloudBytes>{kOld}, std::optional<CloudBytes>{}}) {
        FakePlatform platform;
        platform.files["w"] = kCloud;
        const auto result = SyncCloudFile(platform, "w", kLocal, last_synced);
        EXPECT_EQ(result.action, CloudSyncAction::Conflict);
        EXPECT_EQ(result.cloud, kCloud);
        EXPECT_EQ(platform.files.at("w"), kCloud);
    }
}

TEST(CloudSync, AMissingCopyIsRestoredAndAFailureChangesNothing) {
    FakePlatform platform;
    EXPECT_EQ(SyncCloudFile(platform, "w", {}, {}).action, CloudSyncAction::UpToDate);
    platform.files["w"] = kOld;
    EXPECT_EQ(SyncCloudFile(platform, "w", {}, kOld).action, CloudSyncAction::Download);
    platform.files.clear();
    EXPECT_EQ(SyncCloudFile(platform, "w", kOld, kOld).action, CloudSyncAction::Uploaded);

    platform.files["w"] = kOld;
    platform.fail_writes = true;
    EXPECT_EQ(SyncCloudFile(platform, "w", kLocal, kOld).action, CloudSyncAction::Unavailable);
    platform.fail_reads = true;
    EXPECT_EQ(SyncCloudFile(platform, "w", kLocal, kOld).action, CloudSyncAction::Unavailable);
    EXPECT_EQ(platform.files.at("w"), kOld);
}

} // namespace
