#include "audio/HeadlessAudioHarness.h"
#include "audio/AudioSpatialCluster.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <cstdlib>
#include <random>
#include <type_traits>

namespace Luminumbra::Client {
namespace {
using AllocationCount = std::atomic<std::size_t>;

void* AllocateAudio(std::size_t size, void* data) {
    void* memory = std::malloc(size);
    if (memory)
        ++*static_cast<AllocationCount*>(data);
    return memory;
}

void FreeAudio(void* memory, void* data) {
    if (memory)
        --*static_cast<AllocationCount*>(data);
    std::free(memory);
}

void* ResizeAudio(void* memory, std::size_t size, void* data) {
    if (!size) {
        FreeAudio(memory, data);
        return nullptr;
    }
    if (!memory)
        return AllocateAudio(size, data);
    return std::realloc(memory, size);
}
} // namespace

bool HeadlessAudioHarness::FileTracker::Init() {
    static_assert(std::is_standard_layout_v<FileTracker> && offsetof(FileTracker, vfs) == 0);
    if (ma_default_vfs_init(&vfs, nullptr) != MA_SUCCESS)
        return false;

    // Preserve the native VFS for all I/O, counting only successful transitions.
    opens = 0;
    original = vfs.cb;
    vfs.cb.onOpen = [](ma_vfs* fs, const char* path, ma_uint32 mode, ma_vfs_file* file) {
        auto& tracker = *static_cast<FileTracker*>(fs);
        const auto result = tracker.original.onOpen(fs, path, mode, file);
        if (result == MA_SUCCESS) {
            ++tracker.files;
            ++tracker.opens;
        }
        return result;
    };
    vfs.cb.onOpenW = [](ma_vfs* fs, const wchar_t* path, ma_uint32 mode, ma_vfs_file* file) {
        auto& tracker = *static_cast<FileTracker*>(fs);
        const auto result = tracker.original.onOpenW(fs, path, mode, file);
        if (result == MA_SUCCESS) {
            ++tracker.files;
            ++tracker.opens;
        }
        return result;
    };
    vfs.cb.onClose = [](ma_vfs* fs, ma_vfs_file file) {
        auto& tracker = *static_cast<FileTracker*>(fs);
        const auto result = tracker.original.onClose(fs, file);
        if (result == MA_SUCCESS)
            --tracker.files;
        return result;
    };
    return true;
}

HeadlessAudioHarness::HeadlessAudioHarness(const std::string& root_path)
    : m_manager(root_path) {}

bool HeadlessAudioHarness::Load(const std::string& bank) {
    return Open(bank, false);
}

bool HeadlessAudioHarness::LoadWithMaster(const std::string& bank) {
    return Open(bank, true);
}

bool HeadlessAudioHarness::Open(const std::string& bank, bool master) {
    if (!Shutdown() || Filesystem::capture_content_paths().active() || !m_files.Init())
        return false;

    // Seed before InitEngine so the mixer constructor and bank selection see the same stream.
    m_manager.m_rng.seed(std::mt19937::default_seed);
    auto config = ma_engine_config_init();
    config.noDevice = MA_TRUE;
    config.pResourceManagerVFS = &m_files;
    config.allocationCallbacks = {&m_allocations, AllocateAudio, ResizeAudio, FreeAudio};
    if (!m_manager.InitEngine(ma_engine_init,
                              config,
                              master ? MiniaudioManager::MasterStage::On
                                     : MiniaudioManager::MasterStage::Bypass))
        return false;
    const auto state = m_manager.AcceptanceState();
    if (ma_engine_get_device(m_manager.m_engine.get()) || !state.sfx_routed ||
        !state.ambient_routed || !state.events_routed || !state.ui_routed ||
        !m_manager.LoadBank(bank)) {
        m_manager.Shutdown();
        return false;
    }
    // Start each render with the same bus gains and duck envelope.
    m_manager.SetDuckParams({});
    for (const auto bus :
         {BusId::Master, BusId::Music, BusId::Sfx, BusId::Ambient, BusId::Events, BusId::Ui})
        m_manager.SetBusVolume(bus, 1.0f);
    return true;
}

ma_uint64 HeadlessAudioHarness::Pull(Block& output) {
    output.fill(0.0f);
    if (!m_manager.m_engine)
        return 0;
    constexpr auto frames = MiniaudioManager::kPeriodFrames;
    constexpr float seconds = static_cast<float>(frames) / MiniaudioManager::kSampleRate;
    m_manager.UpdateGraph(seconds);
    ma_uint64 read = 0;
    if (ma_engine_read_pcm_frames(m_manager.m_engine.get(), output.data(), frames, &read) !=
        MA_SUCCESS) {
        output.fill(0.0f);
        return 0;
    }
    return read;
}

bool HeadlessAudioHarness::DumpWav(const std::string& path, std::span<const float> samples) {
    if (!m_manager.m_engine || samples.empty() || samples.size() % 2 != 0)
        return false;
    const auto config = ma_encoder_config_init(
        ma_encoding_format_wav, ma_format_f32, 2, MiniaudioManager::kSampleRate);
    ma_encoder encoder{};
    if (ma_encoder_init_vfs(&m_files, path.c_str(), &config, &encoder) != MA_SUCCESS)
        return false;
    const auto frames = samples.size() / 2;
    ma_uint64 written = 0;
    const auto result = ma_encoder_write_pcm_frames(&encoder, samples.data(), frames, &written);
    ma_encoder_uninit(&encoder);
    return result == MA_SUCCESS && written == frames;
}

AudioGraphResources HeadlessAudioHarness::Resources() const {
    const auto& graph = m_manager;
    const auto sound_nodes = graph.m_activeSounds.size() + graph.m_oneShotSounds.size() +
                             graph.m_propSounds.size() + (graph.m_currentMusic != nullptr) +
                             graph.m_ambientBeds.size() + graph.m_thunderSounds.size();
    // Mixer voices share one master stage, which remains live even when idle.
    const auto voices = sound_nodes + (graph.m_sounds ? graph.m_sounds->PlayingCount() : 0u);
    // Each scheduled thunder sound also owns a low-pass filter.
    const auto nodes = sound_nodes + graph.m_thunderSounds.size() + (graph.m_sounds != nullptr) +
                       graph.m_ambientBeds.size() + graph.m_spatialVoices.size() +
                       (graph.m_engine != nullptr) + (graph.m_reverbNode != nullptr) +
                       (graph.m_sfxGroup != nullptr) + (graph.m_ambientGroup != nullptr) +
                       (graph.m_uiGroup != nullptr) + (graph.m_eventsGroup != nullptr);
    return {voices,
            nodes,
            m_files.files.load(),
            m_allocations.load(),
            graph.m_spatial_cluster->GetActiveSourceCount()};
}

bool HeadlessAudioHarness::Shutdown() {
    m_manager.Shutdown();
    m_manager.m_eventDefinitions.clear();
    return Resources().Empty();
}
} // namespace Luminumbra::Client
