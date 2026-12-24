// Lights and sounds for module components: they follow the values and never touch authority.
#include "../support/GameSessionTestWorld.h"

#include "app/ComponentPresentation.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionModule.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace P = Luminumbra::Persistence;
using namespace Luminumbra::Client;
using App::ComponentPresentation;
using App::ComponentPresenter;
using App::ComponentSound;
using Luminumbra::ComponentCodec;
using Luminumbra::ComponentRecord;
using Luminumbra::Rendering::LightAndEffectRequest;
using Luminumbra::Rendering::LightAndEffectSubmissionQueue;
using Luminumbra::world::GameSession;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;

struct Fire {
    float heat = 1.0f;
    glm::vec3 position{0.0f};
};
using Fires = std::map<std::uint64_t, Fire>;

ComponentCodec FireCodec(Fires& fires) {
    ComponentCodec codec;
    codec.id = "camp.fire";
    codec.version = 1;
    codec.state = &fires;
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& [entity, fire] : *static_cast<const Fires*>(state))
            out.push_back({entity, std::to_string(fire.heat)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord>, std::string&) {
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<Fires*>(state);
            own.clear();
            for (const auto& record : records)
                own[record.entity] = {};
        };
    return codec;
}

ComponentPresentation FirePresentation(const Fires& fires) {
    return {
        .component = "camp.fire",
        .mod_id = 3,
        .state = &fires,
        .lights =
            [](const void* state, const entt::registry&, std::vector<LightAndEffectRequest>& out) {
                for (const auto& [entity, fire] : *static_cast<const Fires*>(state))
                    out.push_back({.source_id = static_cast<std::uint32_t>(entity),
                                   .position = {fire.position.x, fire.position.y, fire.position.z},
                                   .radius_m = 6.0f,
                                   .intensity = fire.heat});
            },
        .sounds =
            [](const void* state, const entt::registry&, std::vector<ComponentSound>& out) {
                for (const auto& [entity, fire] : *static_cast<const Fires*>(state))
                    out.push_back({entity, "fire_loop", fire.position, fire.heat});
            }};
}

// Records voices. Everything else is silent.
class FakeAudio final : public IAudioManager {
public:
    struct Voice {
        AudioEventID event;
        glm::vec3 position{0.0f};
        float volume = -1.0f;
    };
    std::map<AudioEventHandle, Voice> voices;
    int started = 0;
    int setter_calls = 0;

    bool PlayEvent(const AudioEventID& event, AudioEventHandle& handle) override {
        handle = static_cast<AudioEventHandle>(++started);
        voices[handle] = {.event = event};
        return true;
    }
    bool StopEvent(AudioEventHandle handle, bool) override {
        return voices.erase(handle) == 1;
    }
    bool SetEventPosition(AudioEventHandle handle, const glm::vec3& position) override {
        ++setter_calls;
        const auto found = voices.find(handle);
        if (found == voices.end())
            return false;
        found->second.position = position;
        return true;
    }
    bool SetEventVolume(AudioEventHandle handle, float volume) override {
        ++setter_calls;
        const auto found = voices.find(handle);
        if (found == voices.end())
            return false;
        found->second.volume = volume;
        return true;
    }

    bool Init() override {
        return true;
    }
    void Update() override {}
    void Shutdown() override {}
    bool IsPlaybackEnabled() const override {
        return true;
    }
    bool LoadBank(const std::string&) override {
        return true;
    }
    void UnloadBank(const std::string&) override {}
    void SetListenerTransform(const glm::vec3&, const glm::vec3&, const glm::vec3&) override {}
    bool PlayOneShot(const AudioEventID&, const glm::vec3&, BusId) override {
        return true;
    }
    bool PlayOneShot2D(const AudioEventID&, BusId, float) override {
        return true;
    }
    void PlayMusic(const AudioEventID&) override {}
    void StopMusic() override {}
    void PlayAmbientLoop(const AudioEventID&, const glm::vec3&, float) override {}
    void StopAmbientLoop(const AudioEventID&) override {}
    void SetAmbientVolume(const AudioEventID&, float) override {}
    void SetMasterVolume(float) override {}
    void SetMusicVolume(float) override {}
    void SetSfxVolume(float) override {}
    void SetBusVolume(BusId, float) override {}
    bool SetEventParameter(AudioEventHandle, const AudioParamID&, float) override {
        return true;
    }
};

SessionModule FireModule(Fires& fires) {
    SessionModule module;
    module.components = {FireCodec(fires)};
    return module;
}

void Show(ComponentPresenter& presenter,
          const GameSession& session,
          LightAndEffectSubmissionQueue& lights,
          FakeAudio* audio,
          bool audible) {
    presenter.Present(
        session.RegisteredComponents(), session.GetRegistry(), lights, audio, audible);
}

TEST(ComponentPresentation, RefusesUnusableAndDuplicateAdapters) {
    const Fires fires;
    ComponentPresenter presenter;
    EXPECT_FALSE(presenter.Register({.component = "camp.fire"}));
    auto nameless = FirePresentation(fires);
    nameless.component.clear();
    EXPECT_FALSE(presenter.Register(nameless));
    EXPECT_TRUE(presenter.Register(FirePresentation(fires)));
    EXPECT_FALSE(presenter.Register(FirePresentation(fires)));
    presenter.Unregister("camp.fire", nullptr);
    EXPECT_TRUE(presenter.Register(FirePresentation(fires)));
}

TEST(ComponentPresentation, LightsAndSoundsFollowTheValues) {
    Fires fires{{7, {.heat = 0.5f, .position = {1, 2, 3}}}};
    GameSession session;
    LightAndEffectSubmissionQueue lights;
    FakeAudio audio;
    ComponentPresenter presenter;
    ASSERT_TRUE(presenter.Register(FirePresentation(fires)));

    Show(presenter, session, lights, &audio, true);
    EXPECT_TRUE(lights.accepted().empty()) << "The session has no such component yet";
    EXPECT_TRUE(audio.voices.empty());

    ASSERT_EQ(session.RegisterModule("camp", FireModule(fires)), SessionModuleResult::Ok);
    Show(presenter, session, lights, &audio, true);
    ASSERT_EQ(lights.accepted().size(), 1u);
    EXPECT_EQ(lights.accepted()[0].mod_id, 3u);
    EXPECT_EQ(lights.accepted()[0].request.source_id, 7u);
    EXPECT_FLOAT_EQ(lights.accepted()[0].request.intensity, 0.5f);
    ASSERT_EQ(audio.voices.size(), 1u);
    EXPECT_EQ(audio.voices.begin()->second.event, "fire_loop");
    EXPECT_EQ(audio.voices.begin()->second.position, glm::vec3(1, 2, 3));
    EXPECT_FLOAT_EQ(audio.voices.begin()->second.volume, 0.5f);

    // An unchanged voice costs no calls; a changed one moves without a restart.
    const int calls = audio.setter_calls;
    Show(presenter, session, lights, &audio, true);
    EXPECT_EQ(audio.setter_calls, calls);
    fires[7] = {.heat = 0.25f, .position = {4, 2, 3}};
    Show(presenter, session, lights, &audio, true);
    EXPECT_EQ(audio.started, 1);
    EXPECT_EQ(audio.voices.begin()->second.position, glm::vec3(4, 2, 3));
    EXPECT_FLOAT_EQ(audio.voices.begin()->second.volume, 0.25f);

    // Pausing stops the sound and keeps the light.
    lights.reset_frame();
    Show(presenter, session, lights, &audio, false);
    EXPECT_TRUE(audio.voices.empty());
    EXPECT_EQ(lights.accepted().size(), 1u);
    Show(presenter, session, lights, &audio, true);
    EXPECT_EQ(audio.voices.size(), 1u);

    // Leaving the world, losing the entity and leaving the module all end both.
    lights.reset_frame();
    presenter.Silence(&audio);
    EXPECT_TRUE(audio.voices.empty());
    EXPECT_TRUE(lights.accepted().empty());
    Show(presenter, session, lights, &audio, true);
    ASSERT_EQ(audio.voices.size(), 1u);
    ASSERT_EQ(session.UnregisterModule("camp"), SessionModuleResult::Ok);
    lights.reset_frame();
    Show(presenter, session, lights, &audio, true);
    EXPECT_TRUE(audio.voices.empty());
    EXPECT_TRUE(lights.accepted().empty());
}

TEST(ComponentPresentation, EndedAndUnusableSoundsDoNotRestartEveryFrame) {
    Fires fires{{7, {}}};
    GameSession session;
    ASSERT_EQ(session.RegisterModule("camp", FireModule(fires)), SessionModuleResult::Ok);
    LightAndEffectSubmissionQueue lights;
    FakeAudio audio;
    ComponentPresenter presenter;
    ASSERT_TRUE(presenter.Register(FirePresentation(fires)));
    Show(presenter, session, lights, &audio, true);
    audio.voices.clear(); // the sound has ended
    for (int frame = 1; frame < 4; ++frame) {
        fires[7].position.x = static_cast<float>(frame);
        Show(presenter, session, lights, &audio, true);
    }
    EXPECT_EQ(audio.started, 1);
    fires.clear();
    Show(presenter, session, lights, &audio, true);
    fires[7] = {};
    Show(presenter, session, lights, &audio, true);
    EXPECT_EQ(audio.started, 2);

    fires[7].position.y = std::numeric_limits<float>::quiet_NaN();
    Show(presenter, session, lights, &audio, true);
    EXPECT_TRUE(audio.voices.empty());
}

TEST(ComponentPresentation, AuthorityHashIsTheSameWithAndWithoutIt) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto run = [&](bool present, float heat) {
        Fires fires{{7, {.heat = heat, .position = {1, 2, 3}}}};
        LightAndEffectSubmissionQueue lights;
        FakeAudio audio;
        ComponentPresenter presenter;
        EXPECT_TRUE(presenter.Register(FirePresentation(fires)));
        GameSession session;
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        if (!session.CreateTransientWorld("Presentation", "4242", "default"))
            throw std::runtime_error(session.GetWorldOpenError());
        // Creating a world clears module values, so the fire is lit after it.
        EXPECT_EQ(session.RegisterModule("camp", FireModule(fires)), SessionModuleResult::Ok);
        std::string hashes;
        for (int tick = 0; tick < 3; ++tick) {
            if (present) {
                lights.reset_frame();
                Show(presenter, session, lights, &audio, true);
                EXPECT_EQ(lights.accepted().size(), 1u);
                EXPECT_EQ(audio.voices.size(), 1u);
            }
            EXPECT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            const auto result =
                session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
            if (!result.capture)
                throw std::runtime_error("No authority capture");
            hashes += result.capture->composite + '\n';
        }
        return hashes;
    };
    const auto without = run(false, 0.5f);
    EXPECT_EQ(run(true, 0.5f), without);
    EXPECT_NE(run(false, 0.75f), without) << "The hash must cover the component";
}

} // namespace
