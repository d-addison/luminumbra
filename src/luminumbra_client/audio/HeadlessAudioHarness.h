#pragma once

#include "audio/MiniaudioManager.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <span>
#include <string>

namespace Luminumbra::Client {

struct AudioGraphResources {
    std::size_t voices = 0;
    std::size_t nodes = 0;
    std::size_t files = 0;
    std::size_t allocations = 0;
    std::size_t spatial_sources = 0;

    [[nodiscard]] bool Empty() const {
        return voices == 0 && nodes == 0 && files == 0 && allocations == 0 && spatial_sources == 0;
    }
};

// Single control thread. Each load resets bus gains and seeds bank selection.
// The decoder converts source formats to the client's stereo mix rate.
class HeadlessAudioHarness {
public:
    using Block = std::array<float, 2 * MiniaudioManager::kPeriodFrames>;

    explicit HeadlessAudioHarness(const std::string& root_path);

    // A reload drains the previous graph before opening the new bank.
    [[nodiscard]] bool Load(const std::string& bank);
    // The same with the sound mixer and master limiter, as the game runs. Load()
    // leaves them out, so a test can follow one bus sample by sample.
    [[nodiscard]] bool LoadWithMaster(const std::string& bank);
    MiniaudioManager& Manager() {
        return m_manager;
    }

    // Returns one block of interleaved float samples, or zero frames and silence when stopped.
    [[nodiscard]] ma_uint64 Pull(Block& output);
    [[nodiscard]] bool DumpWav(const std::string& path, std::span<const float> samples);
    [[nodiscard]] AudioGraphResources Resources() const;
    [[nodiscard]] bool Shutdown();

private:
    friend struct HeadlessAudioHarnessTestPeer;
    [[nodiscard]] bool Open(const std::string& bank, bool master);
    // The resource worker can open and close streams. Its callbacks and accounting
    // must survive the manager, including its implicit destructor shutdown.
    struct FileTracker {
        ma_default_vfs vfs{};
        ma_vfs_callbacks original{};
        std::atomic<std::size_t> files{0};
        std::atomic<std::size_t> opens{0};

        bool Init();
    } m_files;

    std::atomic<std::size_t> m_allocations{0};
    MiniaudioManager m_manager;
};

} // namespace Luminumbra::Client
