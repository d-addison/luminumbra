#include "../rendering/canopy_fixture.h"
#include "../support/ActiveRegionAcceptanceWorld.h"
#include "../support/AllocationScope.h"
#include "app/FrameAudioState.h"
#include "app/WorldContentKit.h"
#include "audio/EnvironmentalAudioSystem.h"
#include "audio/MiniaudioManager.h"
#include "audio/NullAudioManager.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/BiomeTable.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <new>
#include <nlohmann/json.hpp>
#include <vector>

namespace Luminumbra::TestSupport {
// Populated by the checker after joining the actual candidate snapshot.
Client::App::PartSounds& AudioBindings();
} // namespace Luminumbra::TestSupport

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Client;
namespace fs = std::filesystem;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;
constexpr ma_uint32 frames = 480;
constexpr std::uint64_t siteBase = std::uint64_t{1} << 40;
using Stereo = std::array<float, 2 * frames>;

float Energy(const Stereo& output, std::size_t channel) {
    float sum = 0;
    for (auto i = channel; i < output.size(); i += 2)
        sum += output[i] * output[i];
    return sum;
}

std::size_t Onset(const Stereo& output, std::size_t channel) {
    for (std::size_t i = 0; i < frames; ++i)
        if (std::abs(output[2 * i + channel]) > 0.000001f)
            return i;
    return frames;
}

// Run the engine's real device callback synchronously on ma_backend_null.
// A stopped device keeps this independent of host scheduling and hardware.
class PartAudio : public testing::Test {
protected:
    TestSupport::ScopedTempFile bank{"part-audio-", ".json"};
    MiniaudioManager manager{bank.Path().parent_path().generic_string() + "/"};
    inline static ma_context context{};
    inline static ma_device* device = nullptr;
    inline static ma_uint64 produced = 0;
    inline static bool injectAllocation = false;
    bool initialized = false;
    const App::PartSound* foliage = nullptr;
    const App::PartSound* contact = nullptr;

    static ma_result Initialize(const ma_engine_config* incoming, ma_engine* engine) {
        if (!incoming || incoming->channels != 2 || incoming->sampleRate != 48000 ||
            incoming->periodSizeInFrames != frames)
            return MA_INVALID_ARGS;
        auto config = *incoming;
        config.pContext = &context;
        config.noAutoStart = MA_TRUE;
        config.allocationCallbacks = {nullptr,
                                      [](std::size_t size, void*) {
                                          TestSupport::RecordAllocation();
                                          return std::malloc(size);
                                      },
                                      [](void* p, std::size_t size, void*) {
                                          TestSupport::RecordAllocation();
                                          return std::realloc(p, size);
                                      },
                                      [](void* p, void*) {
                                          std::free(p);
                                      }};
        config.pProcessUserData = engine;
        config.onProcess = [](void* data, float*, ma_uint64 count) {
            produced += count;
            if (injectAllocation) {
                auto* hooks = &static_cast<ma_engine*>(data)->allocationCallbacks;
                ma_free(ma_malloc(16, hooks), hooks);
                ::operator delete(::operator new(16));
            }
        };
        const auto result = ma_engine_init(&config, engine);
        if (result == MA_SUCCESS)
            device = ma_engine_get_device(engine);
        return result;
    }

    // Start each first-mix comparison with an empty graph, including the
    // sound groups' resampler history.
    void StartMixer() {
        manager.Shutdown();
        device = nullptr;
        ASSERT_TRUE(manager.Init(Initialize));
        ASSERT_NE(device, nullptr);
        ASSERT_EQ(device->pContext->backend, ma_backend_null);
        ASSERT_EQ(device->sampleRate, 48000u);
        manager.SetListenerTransform({}, {0, 0, -1}, {0, 1, 0});
        ASSERT_TRUE(manager.LoadBank(bank.Path().filename().string()));
    }

    void SetUp() override {
        for (const auto& [name, sound] : TestSupport::AudioBindings()) {
            if (sound.acousticClass == App::AcousticClass::Contact)
                contact = &sound;
            else if (!foliage || sound.lodCount > foliage->lodCount)
                foliage = &sound;
        }
        ASSERT_NE(contact, nullptr);
        ASSERT_NE(foliage, nullptr);
        const ma_backend backend = ma_backend_null;
        ASSERT_EQ(ma_context_init(&backend, 1, nullptr, &context), MA_SUCCESS);
        initialized = true;
        // A low-level mono pulse train with a distinct onset. Retain the bank's
        // gains and ranges, substituting only local PCM and fixed playback pitch.
        const auto path = (bank.Path().parent_path() / "pulse.wav").string();
        auto format = ma_encoder_config_init(ma_encoding_format_wav, ma_format_s16, 1, 48000);
        ma_encoder encoder{};
        ASSERT_EQ(ma_encoder_init_file(path.c_str(), &format, &encoder), MA_SUCCESS);
        std::array<ma_int16, 4800> samples{};
        for (std::size_t i = 64; i < samples.size(); ++i)
            samples[i] = 512;
        const auto written =
            ma_encoder_write_pcm_frames(&encoder, samples.data(), samples.size(), nullptr);
        ma_encoder_uninit(&encoder);
        ASSERT_EQ(written, MA_SUCCESS);

        std::ifstream input(root / "data/audio/sfx_main.bank.json");
        auto metadata = nlohmann::json::parse(input);
        for (auto& event : metadata.at("events")) {
            event["files"] = {"pulse.wav"};
            event["pitch_variation"] = 0.0f;
        }
        std::ofstream(bank.Path()) << metadata;
        ASSERT_NO_FATAL_FAILURE(StartMixer());
    }

    void TearDown() override {
        manager.Shutdown();
        if (initialized)
            ma_context_uninit(&context);
    }

    Stereo Mix(bool broken = false) {
        Stereo output;
        output.fill(std::numeric_limits<float>::quiet_NaN());
        produced = 0;
        injectAllocation = broken;
        std::size_t calls = 0;
        {
            const TestSupport::AllocationScope scope;
            device->onData(device, output.data(), nullptr, frames);
            calls = scope.calls();
        }
        injectAllocation = false;
        EXPECT_EQ(calls, broken ? 2u : 0u) << "callback allocations";
        EXPECT_EQ(produced, frames) << "null backend underrun";
        EXPECT_TRUE(std::all_of(output.begin(), output.end(), [](float x) {
            return std::isfinite(x);
        })) << "incomplete stereo buffer";
        return output;
    }
};

TEST_F(PartAudio, FirstMixPositionsBothEars) {
    for (const int side : {-1, 1}) {
        if (side == 1) {
            ASSERT_NO_FATAL_FAILURE(StartMixer());
        }
        const auto handle = manager.PlayPart(*foliage, 1, 0, {static_cast<float>(side), 0, 0}, 0);
        ASSERT_NE(handle, 0u);
        const auto output = Mix();
        const auto nearEar = side < 0 ? 0u : 1u;
        const auto farEar = 1u - nearEar;
        EXPECT_GT(Energy(output, nearEar), Energy(output, farEar));
        EXPECT_GT(Energy(output, farEar), 0);
        EXPECT_LT(Onset(output, nearEar), Onset(output, farEar));
        ASSERT_TRUE(manager.StopEvent(handle));
    }
}

TEST_F(PartAudio, CanopyKeepsOneLoopThroughBothSwitchDirections) {
    const auto tree = CanopyTest::Load();
    App::FrameAudioState audio;
    for (float distance : {27.f, 28.f, 48.f, 80.f, 79.f, 47.f, 27.f}) {
        const auto source = tree.source(siteBase, {0, 0, -1}, distance, true);
        const auto previous = audio.canopyHandle;
        const auto cursor = previous ? manager.VoiceFrames(previous) : 0;
        audio.UpdateCanopy(manager, source.sound, source.site, source.level, source.position, 0);
        ASSERT_NE(audio.canopyHandle, 0u);
        if (previous) {
            ASSERT_EQ(audio.canopyHandle, previous);
            EXPECT_EQ(manager.VoiceFrames(previous), cursor);
        }
        const auto samples = Mix();
        EXPECT_GT(Energy(samples, 0), 0);
        EXPECT_GT(manager.VoiceFrames(audio.canopyHandle), cursor);
        EXPECT_EQ(manager.SpatialSources().logical, 1u);
    }
    audio.Reset(&manager);
    EXPECT_EQ(manager.SpatialSources().logical, 0u);
}

TEST_F(PartAudio, LodSwapKeepsHandleAndCursor) {
    constexpr glm::vec3 position{0, 0, -1};
    const auto handle = manager.PlayPart(*foliage, siteBase, 0, position, 0);
    ASSERT_NE(handle, 0u);
    Mix();
    const auto before = manager.VoiceFrames(handle);
    ASSERT_GT(before, 0u);
    ASSERT_GT(foliage->lodCount, 1u);
    const auto last = foliage->lodCount - 1;
    EXPECT_EQ(manager.PlayPart(*foliage, siteBase, last, position, 0), handle);
    EXPECT_EQ(manager.VoiceFrames(handle), before);
    EXPECT_EQ(manager.SpatialSources().logical, 1u);
    EXPECT_EQ(manager.PlayPart(*contact, siteBase, 0, position, 0), 0u);
    EXPECT_EQ(manager.PlayPart(*foliage, siteBase, last + 1, position, 0), 0u);
    EXPECT_EQ(Onset(Mix(), 0), 0u);
    EXPECT_GT(manager.VoiceFrames(handle), before);
    EXPECT_EQ(manager.PlayPart(*foliage, siteBase, 0, position, 0), handle);
}

TEST_F(PartAudio, DryPathAudibleOnFirstCallback) {
    manager.SetGlobalReverb(0, 1, 0);
    ASSERT_NE(manager.PlayPart(*foliage, 1, 0, {}, 0), 0u);
    EXPECT_GT(Energy(Mix(), 0), 0);
}

TEST_F(PartAudio, WetnessAtFixedRoughness) {
    std::ifstream materials(root / "data/common/materials.json");
    const auto registry = nlohmann::json::parse(materials);
    std::ifstream mappings(root / "data/common/atlas_content.json");
    const auto mapping = nlohmann::json::parse(mappings);
    const auto& stone =
        TestSupport::AudioBindings().at(mapping.at("surface").at("Stone").get<std::string>());
    const auto& entries = registry.at("materials");
    const auto material = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.at("name") == "Stone";
    });
    ASSERT_NE(material, entries.end());
    const double roughness = material->at("roughness").get<double>();
    ASSERT_GT(roughness, 0);
    // The mixer receives just the binding and dynamic wetness. The same
    // material row supplies both contacts, including its optical roughness.
    const auto handle = manager.PlayPart(stone, 1, 0, {}, 0);
    ASSERT_NE(handle, 0u);
    Mix();
    const auto dry = Energy(Mix(), 0);
    EXPECT_EQ(manager.PlayPart(stone, 1, 0, {}, 1), handle);
    Mix();
    const auto wet = Energy(Mix(), 0);
    EXPECT_GT(wet, 0);
    EXPECT_LT(wet, dry);
    EXPECT_EQ(material->at("roughness"), roughness);
}

TEST_F(PartAudio, AcousticRoomDrivesTheSameAmbientStageAsDiffuseControls) {
    const auto render = [&] {
        EXPECT_NE(manager.PlayPart(*foliage, 1, 0, {}, 0), 0u);
        for (int i = 0; i < 25; ++i)
            Mix();
        return Mix();
    };
    Client::Audio::AcousticReverbParameters room;
    room.wet = 1.0f;
    room.dry = 0.0f;
    room.decay = 1.5f;
    room.rt60_bands = {2.5f, 1.5f, 0.5f};
    room.pre_delay_ms = 20.0f;
    room.hf_damping = 0.4f;
    manager.SetGlobalReverb(room);
    const auto estimated = render();
    ASSERT_GT(Energy(estimated, 0), 0.0f);

    // Estimated bands already include the absorption that hf_damping summarizes.
    Client::Audio::DiffuseReverbParams direct{
        .wet = 1.0f, .dry = 0.0f, .size = 0.8f, .rt60 = room.rt60_bands};
    ASSERT_NO_FATAL_FAILURE(StartMixer());
    manager.SetGlobalReverb(direct);
    EXPECT_EQ(render(), estimated);

    // Authored damping is a separate control on top of the authored bands.
    ASSERT_NO_FATAL_FAILURE(StartMixer());
    room.from_override = true;
    manager.SetGlobalReverb(room);
    const auto authored = render();
    EXPECT_NE(authored, estimated);
    ASSERT_NO_FATAL_FAILURE(StartMixer());
    direct.damping = 0.4f;
    manager.SetGlobalReverb(direct);
    EXPECT_EQ(render(), authored);
    room.from_override = false;

    ASSERT_NO_FATAL_FAILURE(StartMixer());
    room.rt60_bands.fill(room.decay);
    manager.SetGlobalReverb(room);
    EXPECT_NE(render(), estimated);
}

TEST_F(PartAudio, WeatherPreservesRoomBandsUntilBiomeFallback) {
    EnvironmentalAudioSystem environment(&manager);
    Client::Audio::AcousticReverbOverride room;
    room.label = "stone";
    room.decay = 1.5f;
    room.rt60_bands = Materials::BandValues{2.0f, 1.5f, 1.0f};
    room.hf_damping = 0.4f;
    environment.SetBiomeReverbOverride(room);
    const auto base = environment.UpdateAcousticEnvironment({}, 0.1f);
    ASSERT_TRUE(base.from_override);
    const auto& applied = manager.CurrentReverbParameters();
    for (const float rain : {1.0f, 0.5f, 0.0f}) {
        environment.UpdateAtmosphere({}, rain, 0.0f);
        EXPECT_EQ(applied.override_label, room.label);
        EXPECT_FLOAT_EQ(applied.hf_damping, 0.4f);
        EXPECT_FLOAT_EQ(applied.decay, environment.CurrentAtmosphere().reverb_decay);
        for (std::size_t i = 0; i < base.rt60_bands.size(); ++i) {
            EXPECT_FLOAT_EQ(applied.rt60_bands[i],
                            base.rt60_bands[i] + rain * kAtmosphereReverbDecayBoost);
        }
    }
    // Matching broadband controls still require a switch away from the override.
    environment.ApplyBiomeReverb(room.label, room.wet, room.dry, room.decay);
    EXPECT_FALSE(applied.from_override);
    EXPECT_TRUE(applied.override_label.empty());
    EXPECT_EQ(applied.rt60_bands, (Materials::BandValues{1.5f, 1.5f, 1.5f}));
}

TEST_F(PartAudio, FoliageFollowsBiomeReverb) {
    const auto table = World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(table.ok());
    const auto& desert = table.reverb_for(1);
    const auto& wetland = table.reverb_for(2);
    manager.SetGlobalReverb(desert.wet, desert.dry, desert.decay);
    // The same site, binding and material are used for both measurements.
    const auto handle = manager.PlayPart(*foliage, 1, 0, {}, 0);
    ASSERT_NE(handle, 0u);
    Mix();
    const auto dry = Energy(Mix(), 0);
    EXPECT_EQ(manager.PlayPart(*foliage, 1, 0, {}, 1), handle);
    Mix();
    const auto wet = Energy(Mix(), 0);
    EXPECT_GT(wet, 0);
    EXPECT_LT(wet, dry);
    for (int i = 0; i < 22; ++i)
        Mix();
    const auto arid = Energy(Mix(), 0);
    manager.SetGlobalReverb(wetland.wet, wetland.dry, wetland.decay);
    EXPECT_GT(Energy(Mix(), 0), arid);
}

TEST_F(PartAudio, AbsentOptionalRecordingsStaySilent) {
    // This temporary tree contains no shipping clips.
    fs::copy_file(
        root / "data/audio/sfx_main.bank.json", bank.Path(), fs::copy_options::overwrite_existing);
    ASSERT_TRUE(manager.LoadBank(bank.Path().filename().string()));
    for (const auto& [id, part] : TestSupport::AudioBindings())
        EXPECT_EQ(manager.PlayPart(part, 1, 0, {}, 0), 0u) << id;
    EXPECT_EQ(manager.SpatialSources().logical, 0u);
    EXPECT_EQ(Mix(), Stereo{});
}

TEST_F(PartAudio, PriorityAt65PreservesTraversalAndBreaksTiesBySite) {
    Stereo reference{};
    for (const bool reverse : {false, true}) {
        if (reverse) {
            ASSERT_NO_FATAL_FAILURE(StartMixer());
        }
        std::array<AudioEventHandle, 65> handles{};
        for (std::size_t n = 0; n < handles.size(); ++n) {
            const auto i = reverse ? 64 - n : n;
            handles[i] =
                manager.PlayPart(i == 64 ? *contact : *foliage, siteBase + i, 0, {1, 0, 0}, 0);
            ASSERT_NE(handles[i], 0u);
        }
        const auto state = manager.SpatialSources();
        EXPECT_EQ(state.logical, 65u);
        ASSERT_EQ(state.rendered, 64u);
        for (std::size_t i = 0; i < 63; ++i)
            EXPECT_EQ(state.ids[i], siteBase + i);
        EXPECT_EQ(state.ids.back(), siteBase + 64);
        const auto output = Mix();
        EXPECT_GT(Energy(output, 1), 0);
        if (reverse) {
            EXPECT_EQ(output, reference);
        } else {
            reference = output;
        }
        for (std::size_t i = 0; i < handles.size(); ++i)
            EXPECT_EQ(manager.VoiceFrames(handles[i]) > 0, i != 63) << i;
        EXPECT_TRUE(manager.StopEvent(handles.back()));
        Mix();
        EXPECT_GT(manager.VoiceFrames(handles[63]), 0u);
        for (std::size_t i = 0; i < 64; ++i)
            ASSERT_TRUE(manager.StopEvent(handles[i]));
    }
}

TEST_F(PartAudio, SharedBudgetAndAllocationFreeNullCallbacks) {
    manager.SetGlobalReverb(0.2f, 0.8f, 1.0f);
    for (std::uint64_t i = 0; i < 1021; ++i)
        ASSERT_NE(manager.PlayPart(*foliage, i + 1, 0, {}, 0), 0u);
    manager.PlayAmbientLoop("ambient_stream", {}, 10);
    ASSERT_TRUE(manager.PlayOneShot("footstep_grass", {}));
    ASSERT_TRUE(manager.PlayOneShot("water_rush", {}, BusId::Events));
    EXPECT_EQ(manager.PlayPart(*foliage, 0, 0, {}, 0), 0u);
    AudioEventHandle overflow{};
    EXPECT_FALSE(manager.PlayEvent("footstep_stone", overflow));
    EXPECT_FALSE(manager.PlayOneShot("water_rush", {}));
    const auto state = manager.SpatialSources();
    ASSERT_EQ(state.logical, 1024u);
    ASSERT_EQ(state.rendered, 64u);
    EXPECT_TRUE(std::binary_search(state.ids.begin(), state.ids.end(), 1023u));
    EXPECT_TRUE(std::binary_search(state.ids.begin(), state.ids.end(), 1024u));
    for (int i = 0; i < 32; ++i) {
        const auto output = Mix();
        EXPECT_GT(Energy(output, 0), 0);
        manager.Update();
        EXPECT_EQ(manager.SpatialSources().rendered, 64u);
    }
    EXPECT_LT(manager.SpatialSources().logical, 1024u);
}

TEST_F(PartAudio, AllocationHookSeesTransientCppAndMiniaudioAllocations) {
    ASSERT_NE(manager.PlayPart(*foliage, 1, 0, {}, 0), 0u);
    Mix(true);
    Mix();
}

TEST_F(PartAudio, SilentReplayMatchesEveryAuthorityCheckpoint) {
    NullAudioManager silent;
    ASSERT_TRUE(silent.Init());
    ASSERT_TRUE(silent.LoadBank("absent.bank.json"));
    const auto replay = [&](IAudioManager& audio, std::vector<std::string>& hashes) {
        TestSupport::ActiveRegionAcceptanceWorld fixture(1);
        world::GameSession session;
        fixture.Configure(session);
        fixture.AdoptAuthority(session);
        for (std::size_t tick = 0; tick < 6; ++tick) {
            const glm::vec3 listener(256 + static_cast<float>(tick), 0, 256);
            session.SetLocalPlayerSimulationPosition(listener, true);
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            audio.SetListenerTransform(listener, {0, 0, -1}, {0, 1, 0});
            const auto handle =
                audio.PlayPart(*foliage, siteBase, tick % foliage->lodCount, {256, 0, 255}, 0.5f);
            EXPECT_EQ(handle != 0, audio.IsPlaybackEnabled());
            audio.Update();
            if (audio.IsPlaybackEnabled()) {
                EXPECT_GT(Energy(Mix(), 0), 0);
            }
            const auto result = session.CaptureAuthorityHashes();
            ASSERT_TRUE(result.capture.has_value());
            ASSERT_FALSE(result.capture->composite.empty());
            hashes.push_back(result.capture->composite);
        }
    };
    std::vector<std::string> audible, muted;
    ASSERT_NO_FATAL_FAILURE(replay(manager, audible));
    ASSERT_NO_FATAL_FAILURE(replay(silent, muted));
    ASSERT_EQ(audible.size(), 6u);
    EXPECT_NE(audible.front(), audible.back());
    EXPECT_EQ(muted, audible);
    EXPECT_EQ(silent.RecordedRequestCount(), 0u);
    silent.Shutdown();
}
} // namespace
