// Regression for the per-frame audio spatial-clustering log defect.
//
// FrameAudio::UpdateListenerEnvironment calls MiniaudioManager::SetPhysicsSystem on
// every in-game frame so that a world (re)load rebinds the occlusion raycaster without
// extra plumbing. The binding must be edge-triggered to avoid synchronous logger
// writes per rendered frame on the render thread for unchanged bindings. The log
// record is emitted only when the binding changes, which the manager exposes as a
// change counter so the test does not have to intercept the shared logger.
//
// Device-free: initialization uses either a refusing initializer or a silent
// miniaudio engine configured with noDevice, so these tests never open an audio device.
#include <glm/vec3.hpp>
#include <gtest/gtest.h>

#include "app/FrameAudioState.h"
#include "audio/MiniaudioManager.h"
#include "audio/NullAudioManager.h"
#include "core/Log.h"
#include "core/LogDispatcherSink.h"
#include "luminumbra_common/components/audio/AudioTypes.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/SystemConfig.h"

#include <spdlog/sinks/base_sink.h>

#include "../support/UniqueTempPath.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

namespace {

// Counts binding log records through the synchronized dispatcher without changing
// the shared logger owner or its sink list.
class CountingSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::size_t count = 0;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        const std::string text(msg.payload.data(), msg.payload.size());
        if (text.find("audio spatial clustering") != std::string::npos)
            ++count;
    }
    void flush_() override {}
};

// Distinct non-null pointer values; the pointee is never dereferenced by the binding.
::Luminumbra::Systems::PhysicsSystem* FakePhysics(std::uintptr_t token) {
    return reinterpret_cast<::Luminumbra::Systems::PhysicsSystem*>(token);
}

} // namespace

TEST(AudioPhysicsBinding, RepeatedBindingLogsOnce) {
    auto sink = std::make_shared<CountingSink>();
    Log::GetDispatcherSink()->Attach(sink);
    {
        Luminumbra::Client::MiniaudioManager manager(".");
        auto* physics = FakePhysics(0x1000);
        for (int frame = 0; frame < 1000; ++frame) {
            manager.SetPhysicsSystem(physics);
        }
        manager.SetPhysicsSystem(FakePhysics(0x2000));
    }
    Log::GetDispatcherSink()->Detach(sink);
    EXPECT_EQ(sink->count, 2u); // one bind, one rebind; never one per frame
}

TEST(AudioPhysicsBinding, RepeatedBindingCountsOnce) {
    Luminumbra::Client::MiniaudioManager manager(".");
    auto* physics = FakePhysics(0x1000);
    for (int frame = 0; frame < 1000; ++frame) {
        manager.SetPhysicsSystem(physics);
    }
    EXPECT_EQ(manager.physics_binding_changes(), 1u);
}

TEST(AudioPhysicsBinding, CountsOnlyPointerChanges) {
    Luminumbra::Client::MiniaudioManager manager(".");
    manager.SetPhysicsSystem(nullptr); // no change from the initial unbound state
    EXPECT_EQ(manager.physics_binding_changes(), 0u);
    manager.SetPhysicsSystem(FakePhysics(0x1000));
    manager.SetPhysicsSystem(FakePhysics(0x1000));
    manager.SetPhysicsSystem(FakePhysics(0x2000)); // world reload rebinds to a new system
    manager.SetPhysicsSystem(nullptr);             // world unloaded
    manager.SetPhysicsSystem(nullptr);
    EXPECT_EQ(manager.physics_binding_changes(), 3u);
}

TEST(AudioPhysicsBinding, FailedDeviceInitializationReportsUnavailableAndSuppressesPlayback) {
    auto sink = std::make_shared<CountingSink>();
    Log::GetDispatcherSink()->Attach(sink);
    Luminumbra::Client::MiniaudioManager manager(".");
    const bool initialized =
        manager.Init([](const ma_engine_config*, ma_engine*) -> ma_result { return MA_NO_DEVICE; });
    Log::GetDispatcherSink()->Detach(sink);
    EXPECT_FALSE(initialized);
    EXPECT_FALSE(manager.IsPlaybackEnabled());
    manager.SetMasterVolume(1.0f);
    manager.SetMusicVolume(1.0f);
    manager.SetSfxVolume(1.0f);
    EXPECT_FALSE(manager.PlayOneShot2D("ui_click"));
    manager.Shutdown();
    EXPECT_FALSE(manager.IsPlaybackEnabled());
}

namespace {
std::atomic<std::size_t>& RejectedAudioAllocationSize() {
    static std::atomic<std::size_t> rejected_size{0};
    return rejected_size;
}

std::atomic<std::size_t>& AudioAllocations() {
    static std::atomic<std::size_t> allocations{0};
    return allocations;
}

void* CountAudioMalloc(std::size_t size, void*) {
    if (size == 0 || size == RejectedAudioAllocationSize().load())
        return nullptr;
    void* allocation = std::malloc(size);
    if (allocation)
        ++AudioAllocations();
    return allocation;
}

void CountAudioFree(void* allocation, void*) {
    if (allocation)
        --AudioAllocations();
    std::free(allocation);
}

void* CountAudioRealloc(void* allocation, std::size_t size, void*) {
    if (size == 0) {
        CountAudioFree(allocation, nullptr);
        return nullptr;
    }
    if (size == RejectedAudioAllocationSize().load())
        return nullptr;
    const bool was_empty = allocation == nullptr;
    void* replacement = std::realloc(allocation, size);
    if (replacement && was_empty)
        ++AudioAllocations();
    return replacement;
}

ma_result InitSilentAudio(const ma_engine_config*, ma_engine* engine) {
    auto config = ma_engine_config_init();
    config.noDevice = MA_TRUE;
    config.channels = 2;
    config.sampleRate = 48000;
    config.allocationCallbacks = {nullptr, CountAudioMalloc, CountAudioRealloc, CountAudioFree};
    return ma_engine_init(&config, engine);
}
} // namespace

TEST(AudioPhysicsBinding, AcceptanceNullPreservesLoadedPreferencesAndFlagPrecedence) {
    using namespace Luminumbra::Client;
    const Luminumbra::TestSupport::ScopedTempFile saved("audio-preferences-", ".json");
    {
        std::ofstream output(saved.Path());
        output << R"({"user":{"audio":{"master":0.75,"music":0.5,"sfx":0.25}}})";
        ASSERT_TRUE(output.good());
    }
    const auto settings = luminumbra::core::SystemConfig::LoadLayered({}, saved.Path());
    const auto& user = settings.user();
    const AudioVolumes loaded{user.audio_master, user.audio_music, user.audio_sfx};
    ASSERT_FLOAT_EQ(loaded.master, 0.75f);
    ASSERT_FLOAT_EQ(loaded.music, 0.5f);
    ASSERT_FLOAT_EQ(loaded.sfx, 0.25f);
    for (const bool enable_requested : {false, true}) {
        NullAudioManager manager({}, NullAudioActivation::ExplicitNoAudio);
        ASSERT_TRUE(manager.Init());
        manager.SetMasterVolume(loaded.master);
        manager.SetMusicVolume(loaded.music);
        manager.SetSfxVolume(loaded.sfx);
        manager.PlayMusic("suppressed");
        const auto evidence = BuildAudioAcceptance(
            {.no_audio = true, .enable_audio = enable_requested, .telemetry = false},
            loaded,
            AudioVolumes{user.audio_master, user.audio_music, user.audio_sfx},
            manager.AcceptanceState(),
            {.present = 3, .disabled = 3});
        EXPECT_EQ(evidence["schema"], "luminumbra.audio_acceptance.v1");
        EXPECT_EQ(evidence["resolution"]["requested_mode"], "null");
        EXPECT_EQ(evidence["resolution"]["resolved_mode"], "null");
        EXPECT_EQ(evidence["resolution"]["reason"], "flag");
        EXPECT_EQ(evidence["resolution"]["enable_audio_requested"], enable_requested);
        EXPECT_EQ(evidence["no_audio_precedence"], true);
        EXPECT_EQ(evidence["backend"]["engine_initialized"], false);
        EXPECT_EQ(evidence["backend"]["device_started"], false);
        EXPECT_EQ(evidence["backend"]["playback_enabled"], false);
        EXPECT_EQ(evidence["backend"]["routing"]["sfx"], false);
        EXPECT_EQ(evidence["saved_volumes"]["loaded"], evidence["saved_volumes"]["in_effect"]);
        EXPECT_EQ(evidence["saved_volumes"]["unchanged"], true);
        EXPECT_EQ(evidence["saved_volumes"]["playback_gains"], nullptr);
        EXPECT_EQ(evidence["controls_disabled"], true);
        EXPECT_EQ(evidence["controls"]["match_playback"], true);
        EXPECT_EQ(evidence["telemetry"]["enabled"], false);
        EXPECT_EQ(evidence["telemetry"]["opt_in_only"], true);
        EXPECT_EQ(evidence["telemetry"]["retained_requests"], 0);
        manager.Shutdown();
    }
}

TEST(AudioPhysicsBinding, AcceptanceObservesTelemetryAndUnknownControlsWithoutInventingSuccess) {
    using namespace Luminumbra::Client;
    const Luminumbra::TestSupport::ScopedTempFile telemetry("audio-evidence-", ".json");
    NullAudioManager manager(telemetry.Path(), NullAudioActivation::ExplicitNoAudio);
    ASSERT_TRUE(manager.Init());
    manager.PlayMusic("suppressed");
    for (const auto controls : {AudioControlState{},
                                AudioControlState{2, 2},
                                AudioControlState{3, 0},
                                AudioControlState{3, 2}}) {
        const auto evidence =
            BuildAudioAcceptance({.no_audio = true, .enable_audio = true, .telemetry = true},
                                 AudioVolumes{},
                                 AudioVolumes{0.5f, 1.0f, 1.0f},
                                 manager.AcceptanceState(),
                                 controls);
        EXPECT_EQ(evidence["telemetry"]["enabled"], true);
        EXPECT_EQ(evidence["telemetry"]["retained_requests"], 1);
        EXPECT_EQ(evidence["telemetry"]["opt_in_only"], true);
        EXPECT_EQ(evidence["saved_volumes"]["unchanged"], false);
        if (controls.present == 3) {
            EXPECT_EQ(evidence["controls_disabled"], false);
            EXPECT_EQ(evidence["controls"]["match_playback"], false);
        } else {
            EXPECT_EQ(evidence["controls_disabled"], nullptr);
            EXPECT_EQ(evidence["controls"]["match_playback"], nullptr);
        }
    }
    AudioBackendState unknown;
    unknown.mode = "unknown";
    const auto unknown_evidence = BuildAudioAcceptance({}, {}, {}, unknown, {});
    EXPECT_EQ(unknown_evidence["resolution"]["resolved_mode"], "unknown");
    EXPECT_EQ(unknown_evidence["controls_disabled"], nullptr);
    const auto unexpected = BuildAudioAcceptance({}, {}, {}, manager.AcceptanceState(), {});
    EXPECT_EQ(unexpected["telemetry"]["opt_in_only"], false);
    EXPECT_EQ(unexpected["saved_volumes"]["unchanged"], nullptr);
    EXPECT_EQ(unexpected["saved_volumes"]["loaded"], nullptr);
    manager.Shutdown();
}

TEST(AudioPhysicsBinding, AcceptanceDeviceRequiresAStartedDeviceBeyondEngineInitialization) {
    using namespace Luminumbra::Client;
    MiniaudioManager manager(".");
    const AudioVolumes loaded{0.75f, 0.5f, 0.25f};
    const auto before = BuildAudioAcceptance({}, loaded, loaded, manager.AcceptanceState(), {});
    EXPECT_EQ(before["resolution"]["requested_mode"], "device");
    EXPECT_EQ(before["resolution"]["resolved_mode"], "device");
    EXPECT_EQ(before["resolution"]["reason"], "default");
    EXPECT_EQ(before["backend"]["engine_initialized"], false);
    EXPECT_EQ(before["backend"]["device_started"], false);
    ASSERT_TRUE(manager.Init(InitSilentAudio));
    manager.SetMasterVolume(loaded.master);
    manager.SetMusicVolume(loaded.music);
    manager.SetSfxVolume(loaded.sfx);
    const auto evidence = BuildAudioAcceptance(
        {}, loaded, loaded, manager.AcceptanceState(), {.present = 3, .disabled = 0});
    EXPECT_EQ(evidence["backend"]["engine_initialized"], true);
    EXPECT_EQ(evidence["backend"]["playback_enabled"], true);
    // A noDevice engine must never masquerade as activated hardware.
    EXPECT_EQ(evidence["backend"]["device_started"], false);
    for (const char* bus : {"sfx", "ambient", "events", "ui"}) {
        EXPECT_EQ(evidence["backend"]["routing"][bus], true);
    }
    EXPECT_EQ(evidence["saved_volumes"]["playback_gains"], AudioVolumesToJson(loaded));
    EXPECT_EQ(evidence["saved_volumes"]["unchanged"], true);
    EXPECT_EQ(evidence["controls_disabled"], false);
    EXPECT_EQ(evidence["controls"]["match_playback"], true);
    EXPECT_EQ(evidence["no_audio_precedence"], nullptr);
    manager.SetMasterVolume(0.0f);
    const auto muted = manager.AcceptanceState();
    manager.Shutdown();
    ASSERT_TRUE(muted.playback_volumes.has_value());
    if (muted.playback_volumes.has_value()) {
        EXPECT_FLOAT_EQ(muted.playback_volumes->master, 0.0f);
    }
    EXPECT_TRUE(muted.playback_enabled);
    const auto after = manager.AcceptanceState();
    EXPECT_FALSE(after.engine_initialized);
    EXPECT_FALSE(after.device_started);
    EXPECT_FALSE(after.playback_enabled);
    EXPECT_FALSE(after.sfx_routed);
    EXPECT_FALSE(after.playback_volumes.has_value());
    ASSERT_FALSE(manager.Init([](const ma_engine_config*, ma_engine*) { return MA_NO_DEVICE; }));
    const auto failed = manager.AcceptanceState();
    EXPECT_FALSE(failed.engine_initialized);
    EXPECT_FALSE(failed.device_started);
    EXPECT_FALSE(failed.playback_enabled);
    manager.Shutdown();
}

TEST(AudioPhysicsBinding, FailedFileLoadsReleaseAllocationsAndLeaveNoWindNode) {
    EXPECT_EQ(CountAudioMalloc(0, nullptr), nullptr);
    const Luminumbra::TestSupport::ScopedTempFile temp("audio-load-", ".json");
    const auto root = temp.Path().parent_path();
    {
        std::ofstream output(temp.Path());
        output << R"({"events":{"missing":{"files":["missing.ogg"]},
                   "invalid":{"files":["invalid.ogg"]},
                   "empty":{"files":["empty.ogg"]},
                   "valid":{"files":["valid.wav"]}}})";
        ASSERT_TRUE(output.good());
    }
    {
        const std::ofstream output(root / "empty.ogg", std::ios::binary);
        ASSERT_TRUE(output.good());
    }
    {
        // Two mono PCM16 samples at 48 kHz; all RIFF lengths match the fixed 48-byte file.
        constexpr std::array<unsigned char, 48> wave = {
            'R', 'I', 'F', 'F', 40,  0,   0,   0,   'W',  'A',  'V', 'E', 'f', 'm',  't', ' ',
            16,  0,   0,   0,   1,   0,   1,   0,   0x80, 0xbb, 0,   0,   0,   0x77, 1,   0,
            2,   0,   16,  0,   'd', 'a', 't', 'a', 4,    0,    0,   0,   0,   0,    0,   0};
        std::ofstream output(root / "valid.wav", std::ios::binary);
        output.write(reinterpret_cast<const char*>(wave.data()),
                     static_cast<std::streamsize>(wave.size()));
        ASSERT_TRUE(output.good());
    }
    {
        std::ofstream output(root / "invalid.ogg", std::ios::binary);
        output << "partial audio bytes";
        ASSERT_TRUE(output.good());
    }
    auto sink = std::make_shared<CountingSink>();
    Log::GetDispatcherSink()->Attach(sink);
    {
        Luminumbra::Client::MiniaudioManager manager(root.generic_string() + "/");
        const bool initialized = manager.Init(InitSilentAudio);
        EXPECT_TRUE(initialized);
        if (initialized) {
            EXPECT_TRUE(manager.LoadBank(temp.Path().filename().generic_string()));
            // Engine init may return before the resource worker frees its thread-start
            // proxy. A successful stream and ordered stop synchronize that startup
            // before capturing the steady-state baseline on Windows and POSIX.
            const auto startup_allocations = AudioAllocations().load();
            manager.PlayMusic("valid");
            EXPECT_GT(AudioAllocations().load(), startup_allocations);
            manager.StopMusic();
            const auto baseline = AudioAllocations().load();
            // Reuse the same paths after refusal, including the streamed music path.
            // Every failed load must release its own resources before returning.
            for (const char* event : {"missing", "invalid", "empty", "missing", "invalid"}) {
                SCOPED_TRACE(event);
                Luminumbra::Common::AudioEventHandle handle{};
                EXPECT_FALSE(manager.PlayEvent(event, handle));
                EXPECT_EQ(AudioAllocations().load(), baseline);
                EXPECT_FALSE(manager.PlayOneShot2D(event));
                EXPECT_EQ(AudioAllocations().load(), baseline);
                EXPECT_FALSE(manager.PlayOneShot(event, glm::vec3(0)));
                EXPECT_EQ(AudioAllocations().load(), baseline);
                manager.PlayMusic(event);
                EXPECT_EQ(AudioAllocations().load(), baseline);
                manager.PlayAmbientLoop(event, glm::vec3(0), 10.0f);
                EXPECT_EQ(AudioAllocations().load(), baseline);
                manager.SetAmbientBedTarget(event, 1.f);
                EXPECT_EQ(manager.AmbientBedCount(), 0u);
                EXPECT_EQ(AudioAllocations().load(), baseline);
            }
            manager.SetWindParameters(glm::vec3(1), 1.0f);
            EXPECT_EQ(AudioAllocations().load(), baseline);
            manager.SetWindParameters(glm::vec3(1), 0.0f);
            // Fail the path copy before any load job is posted. Cleanup must not
            // wait for a job which never ran, and the next load must still work.
            RejectedAudioAllocationSize().store((root / "valid.wav").generic_string().size() + 1);
            manager.PlayMusic("valid");
            RejectedAudioAllocationSize().store(0);
            EXPECT_EQ(AudioAllocations().load(), baseline);
            // 0.11.22 allocates two one-second float32 stream pages. Exercise failure
            // after decoder init, then successful reuse and explicit node teardown.
            RejectedAudioAllocationSize().store(std::size_t{2} * 48000 * sizeof(float));
            manager.PlayMusic("valid");
            RejectedAudioAllocationSize().store(0);
            EXPECT_EQ(AudioAllocations().load(), baseline);
            manager.PlayMusic("valid");
            EXPECT_GT(AudioAllocations().load(), baseline);
            manager.StopMusic();
            EXPECT_EQ(AudioAllocations().load(), baseline);
        }
        manager.Shutdown();
    }
    Log::GetDispatcherSink()->Detach(sink);
    EXPECT_EQ(AudioAllocations().load(), 0u);
}

namespace {
void CheckOptionalCaptureAudio(ma_vfs* vfs) {
    namespace paths = Luminumbra::Filesystem;
    const auto absent = paths::capture_content_paths().root() / "assets/audio/missing.wav";
    ma_vfs_file missing = nullptr;
    EXPECT_EQ(ma_vfs_open(vfs, absent.string().c_str(), MA_OPEN_MODE_READ, &missing), MA_IO_ERROR);
    EXPECT_EQ(missing, nullptr);
    EXPECT_EQ(ma_vfs_open_w(vfs, absent.wstring().c_str(), MA_OPEN_MODE_READ, &missing),
              MA_IO_ERROR);
    EXPECT_EQ(missing, nullptr);
    EXPECT_FALSE(paths::capture_content_paths().refused());
}
} // namespace

// CTest discovers this case in its own process: the capture policy is configured
// once, before the initializer receives miniaudio's public VFS interface.
TEST(CaptureAudioInput, DeferredReadersOwnVerifiedBytes) {
    namespace fs = std::filesystem;
    namespace paths = Luminumbra::Filesystem;
    const Luminumbra::TestSupport::ScopedTempFile temp("audio-content-", ".tmp");
    const auto root = temp.Path().parent_path();
    for (const auto* tree : paths::kCaptureContentTrees)
        fs::create_directories(root / tree);
    const auto payload = root / "data/payload";
    std::ofstream(payload, std::ios::binary) << "verified\r\n";
    std::ofstream(root / "outside", std::ios::binary) << "private bytes";
    paths::capture_content_paths().enable(root);
    auto sink = std::make_shared<CountingSink>();
    Log::GetDispatcherSink()->Attach(sink);
    Luminumbra::Client::MiniaudioManager manager(paths::GenericPathString(root) + '/');
    std::ofstream(root / "data/optional.bank.json")
        << R"({"events":{"optional":{"files":["assets/audio/sfx/ui/button_click.mp3"]}}})";
    EXPECT_TRUE(manager.LoadBank("data/optional.bank.json"));
    EXPECT_FALSE(paths::capture_content_paths().refused());
    const bool initialized = manager.Init([](const ma_engine_config* config, ma_engine*) {
        if (!config || !config->pResourceManagerVFS) {
            ADD_FAILURE() << "Capture must supply an owning byte VFS";
            return MA_NO_DEVICE;
        }
        auto* vfs = config->pResourceManagerVFS;
        CheckOptionalCaptureAudio(vfs);
        const auto path = paths::capture_content_paths().root() / "data/payload";
        ma_vfs_file file = nullptr;
        const auto narrow = path.string();
        EXPECT_EQ(ma_vfs_open(vfs, narrow.c_str(), MA_OPEN_MODE_READ, &file), MA_SUCCESS);
        if (!file)
            return MA_NO_DEVICE;
        // No source handle remains open: replacing source bytes is legal on
        // Windows too, and delayed decoder reads must still see the owned copy.
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "replaced";
        std::array<char, 32> bytes{};
        std::size_t count = 0;
        EXPECT_EQ(ma_vfs_read(vfs, file, bytes.data(), bytes.size(), &count), MA_SUCCESS);
        EXPECT_EQ(std::string(bytes.data(), count), "verified\r\n");
        EXPECT_EQ(ma_vfs_read(vfs, file, bytes.data(), bytes.size(), &count), MA_AT_END);
        EXPECT_EQ(count, 0u);
        EXPECT_EQ(ma_vfs_read(vfs, file, bytes.data(), 0, &count), MA_SUCCESS);
        ma_file_info info{};
        EXPECT_EQ(ma_vfs_info(vfs, file, &info), MA_SUCCESS);
        EXPECT_EQ(info.sizeInBytes, 10u);
        EXPECT_EQ(ma_vfs_seek(vfs, file, -2, ma_seek_origin_end), MA_SUCCESS);
        ma_int64 cursor = 0;
        EXPECT_EQ(ma_vfs_tell(vfs, file, &cursor), MA_SUCCESS);
        EXPECT_EQ(cursor, 8);
        EXPECT_EQ(ma_vfs_seek(vfs, file, -8, ma_seek_origin_current), MA_SUCCESS);
        EXPECT_EQ(ma_vfs_seek(vfs, file, 11, ma_seek_origin_start), MA_BAD_SEEK);
        EXPECT_EQ(
            ma_vfs_seek(vfs, file, std::numeric_limits<ma_int64>::min(), ma_seek_origin_current),
            MA_BAD_SEEK);
        EXPECT_EQ(ma_vfs_seek(vfs, file, 0, static_cast<ma_seek_origin>(3)), MA_BAD_SEEK);
        EXPECT_EQ(ma_vfs_tell(vfs, file, &cursor), MA_SUCCESS);
        EXPECT_EQ(cursor, 0);
        EXPECT_EQ(ma_vfs_write(vfs, file, bytes.data(), 1, &count), MA_ACCESS_DENIED);
        EXPECT_EQ(count, 0u);
        EXPECT_EQ(ma_vfs_close(vfs, file), MA_SUCCESS);
        const auto wide = path.wstring();
        EXPECT_EQ(ma_vfs_open_w(vfs, wide.c_str(), MA_OPEN_MODE_READ, &file), MA_SUCCESS);
        if (file) {
            EXPECT_EQ(ma_vfs_close(vfs, file), MA_SUCCESS);
        }
        EXPECT_EQ(ma_vfs_open(vfs, narrow.c_str(), MA_OPEN_MODE_WRITE, &file), MA_ACCESS_DENIED);
        EXPECT_EQ(file, nullptr);
        for (const auto* relative : {"outside", "data/missing", "data"}) {
            const auto refused = (paths::capture_content_paths().root() / relative).string();
            EXPECT_EQ(ma_vfs_open(vfs, refused.c_str(), MA_OPEN_MODE_READ, &file), MA_IO_ERROR);
            EXPECT_EQ(file, nullptr);
        }
        EXPECT_TRUE(paths::capture_content_paths().refused());
        return MA_NO_DEVICE;
    });
    EXPECT_FALSE(initialized);
    manager.Shutdown();
    {
        // Two mono PCM16 samples; the existing decoder accepts this 48-byte file.
        constexpr std::array<unsigned char, 48> wave = {
            'R', 'I', 'F', 'F', 40,  0,   0,   0,   'W',  'A',  'V', 'E', 'f', 'm',  't', ' ',
            16,  0,   0,   0,   1,   0,   1,   0,   0x80, 0xbb, 0,   0,   0,   0x77, 1,   0,
            2,   0,   16,  0,   'd', 'a', 't', 'a', 4,    0,    0,   0,   0,   0,    0,   0};
        std::ofstream output(root / "data/valid.wav", std::ios::binary);
        output.write(reinterpret_cast<const char*>(wave.data()),
                     static_cast<std::streamsize>(wave.size()));
        EXPECT_TRUE(output.good());
    }
    std::ofstream(root / "data/initial.bank.json")
        << R"({"events":{"retained":{"files":["data/valid.wav"]}}})";
    std::ofstream(root / "data/refused.bank.json")
        << R"({"events":{"a-new":{"files":["data/valid.wav"]},"retained":{"files":["data/missing.wav"]}}})";
    std::ofstream(root / "data/malformed.bank.json") << R"({"events":{"retained":{}}})";
    std::ofstream(root / "data/invalid.bank.json") << R"({"events":{"retained":{"files":[42]}}})";
    const bool silent_initialized =
        manager.Init([](const ma_engine_config* capture, ma_engine* engine) {
            if (!capture || !capture->pResourceManagerVFS)
                return MA_INVALID_ARGS;
            auto config = *capture;
            config.noDevice = MA_TRUE;
            config.channels = 2;
            config.sampleRate = 48000;
            return ma_engine_init(&config, engine);
        });
    EXPECT_TRUE(silent_initialized);
    if (silent_initialized) {
        EXPECT_TRUE(manager.LoadBank("data/initial.bank.json"));
        EXPECT_FALSE(manager.LoadBank("data/refused.bank.json"));
        EXPECT_FALSE(manager.LoadBank("data/malformed.bank.json"));
        EXPECT_FALSE(manager.LoadBank("data/invalid.bank.json"));
        EXPECT_FALSE(manager.PlayOneShot2D("a-new"));
        EXPECT_TRUE(manager.PlayOneShot2D("retained"));
    }
    manager.Shutdown();
    Log::GetDispatcherSink()->Detach(sink);
}

// Crash regression (Windows RenderWorkloadSaveLoadIntegrated, 0xC0000005 right after
// "World generation phase complete. Entering world." in the reloaded phase).
//
// GameSession destroys the old PhysicsSystem when a save is loaded, but the audio spatial
// cluster keeps a NON-OWNING PhysicsSystem*. It is only rebound by UpdateListenerEnvironment
// in the NEXT in-game frame, and the main loop runs audioManager->Update() BEFORE that. With
// a live 3D voice, Update() -> QueryOcclusion() dereferenced the freed physics world.
// FrameAudioState::Reset is the world-replacement boundary and must therefore unbind it.
// The fake pointer below is never mapped: before the fix Update() faults on it.
TEST(AudioPhysicsBinding, WorldReplacementResetUnbindsPhysicsBeforeNextUpdate) {
    const Luminumbra::TestSupport::ScopedTempFile bank("audio-reload-", ".json");
    const auto root = bank.Path().parent_path();
    {
        std::ofstream output(bank.Path());
        output << R"({"events":{"loop3d":{"files":["reload-valid.wav"],"looping":true}}})";
        ASSERT_TRUE(output.good());
    }
    {
        // Two mono PCM16 samples at 48 kHz; all RIFF lengths match the fixed 48-byte file.
        constexpr std::array<unsigned char, 48> wave = {
            'R', 'I', 'F', 'F', 40,  0,   0,   0,   'W',  'A',  'V', 'E', 'f', 'm',  't', ' ',
            16,  0,   0,   0,   1,   0,   1,   0,   0x80, 0xbb, 0,   0,   0,   0x77, 1,   0,
            2,   0,   16,  0,   'd', 'a', 't', 'a', 4,    0,    0,   0,   0,   0,    0,   0};
        std::ofstream output(root / "reload-valid.wav", std::ios::binary);
        output.write(reinterpret_cast<const char*>(wave.data()),
                     static_cast<std::streamsize>(wave.size()));
        ASSERT_TRUE(output.good());
    }
    Luminumbra::Client::MiniaudioManager manager(root.generic_string() + "/");
    ASSERT_TRUE(manager.Init(InitSilentAudio));
    ASSERT_TRUE(manager.LoadBank(bank.Path().filename().generic_string()));
    Luminumbra::Common::AudioEventHandle handle{};
    ASSERT_TRUE(manager.PlayEvent("loop3d", handle)); // live 3D voice, occlusion-tracked

    // In-game frames bind the live physics world every frame.
    manager.SetPhysicsSystem(FakePhysics(0x1000));
    ASSERT_EQ(manager.physics_binding_changes(), 1u);

    // Save load: world replacement resets the frame-audio state while the old physics world
    // is destroyed by GameSession.
    Luminumbra::Client::App::FrameAudioState state;
    state.Reset(&manager);
    ASSERT_EQ(manager.physics_binding_changes(), 2u)
        << "FrameAudioState::Reset left the audio cluster bound to the destroyed PhysicsSystem";

    // First loop iteration after the reload runs Update() before any rebinding. Two ticks
    // cross the cluster's 30 Hz throttle.
    manager.Update();
    manager.Update();

    // The next in-game frame rebinds to the NEW world.
    manager.SetPhysicsSystem(FakePhysics(0x2000));
    EXPECT_EQ(manager.physics_binding_changes(), 3u);
    manager.Shutdown();
}

TEST(AudioPhysicsBinding, DetachPhysicsSystemIsIdempotentAndUnbindsOnce) {
    Luminumbra::Client::MiniaudioManager manager(".");
    manager.DetachPhysicsSystem(); // never bound: no change
    EXPECT_EQ(manager.physics_binding_changes(), 0u);
    manager.SetPhysicsSystem(FakePhysics(0x1000));
    manager.DetachPhysicsSystem();
    manager.DetachPhysicsSystem();
    EXPECT_EQ(manager.physics_binding_changes(), 2u);
    Luminumbra::Client::IAudioManager& iface = manager;
    iface.DetachPhysicsSystem(); // virtual dispatch reaches the override
    EXPECT_EQ(manager.physics_binding_changes(), 2u);
}

TEST(AudioPhysicsBinding, SetGlobalReverbAcceptsAcousticReverbParameters) {
    Luminumbra::Client::MiniaudioManager manager(".");
    ASSERT_TRUE(manager.Init(InitSilentAudio));

    Luminumbra::Client::Audio::AcousticReverbParameters params;
    params.wet = 0.44f;
    params.dry = 0.56f;
    params.decay = 2.4f;
    params.rt60_bands = {2.8f, 2.4f, 1.9f};
    params.pre_delay_ms = 28.0f;
    params.hf_damping = 0.35f;
    params.diffusion = 0.72f;
    params.from_override = false;

    manager.SetGlobalReverb(params);
    const auto& applied = manager.CurrentReverbParameters();
    EXPECT_FLOAT_EQ(applied.wet, 0.44f);
    EXPECT_FLOAT_EQ(applied.dry, 0.56f);
    EXPECT_FLOAT_EQ(applied.decay, 2.4f);
    EXPECT_FLOAT_EQ(applied.rt60_bands[0], 2.8f);
    EXPECT_FLOAT_EQ(applied.pre_delay_ms, 28.0f);
    EXPECT_FLOAT_EQ(applied.hf_damping, 0.35f);
    EXPECT_FLOAT_EQ(applied.diffusion, 0.72f);

    manager.Shutdown();
}
