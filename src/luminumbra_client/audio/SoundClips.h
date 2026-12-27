#pragma once

// Decoded recordings, ready for the audio thread. Decoding runs on a worker, so
// neither the game loop nor the audio callback waits for a file.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Luminumbra::Client::Audio {

struct SoundClip {
    std::vector<float> samples; // Interleaved, 48 kHz. Empty once packed.
    std::uint32_t channels = 1; // 1 or 2
    // Measured by SoundClipStore: loudest 400 ms, and the average of the whole clip.
    float peak_lufs = -120.0f;
    float mean_lufs = -120.0f;

    // The same samples in half the memory: 16 bits each, in steps of `step`.
    std::vector<std::int16_t> packed;
    float step = 0.0f;

    [[nodiscard]] std::size_t Frames() const noexcept {
        return channels > 0 ? std::max(samples.size(), packed.size()) / channels : 0;
    }
    [[nodiscard]] float Sample(std::size_t index) const noexcept {
        return packed.empty() ? samples[index] : static_cast<float>(packed[index]) * step;
    }
    // Moves `samples` to `packed`. The loudest sample uses the whole range.
    void Pack();
};

// Fills `clip` with 48 kHz samples, or returns false. Called on the worker.
using SoundClipDecoder = std::function<bool(const std::string& path, SoundClip& clip)>;

class SoundClipStore {
public:
    enum class State : std::uint8_t {
        Pending,
        Ready,
        Failed
    };

    SoundClipStore(std::vector<std::string> paths, SoundClipDecoder decoder);
    ~SoundClipStore();
    SoundClipStore(const SoundClipStore&) = delete;
    SoundClipStore& operator=(const SoundClipStore&) = delete;

    // A path that starts with this is never decoded. Its entry is a slot for a recording that
    // someone else holds, such as one line of speech that a pack store loaded on demand.
    static constexpr std::string_view kLentPrefix = "lent:";
    [[nodiscard]] static bool IsLentPath(std::string_view path) noexcept {
        return path.starts_with(kLentPrefix);
    }
    // Control thread. Lend puts `clip` in a lent slot and makes it ready; Recall empties it
    // again. The lender keeps the clip alive until the audio thread cannot be reading it any
    // more, which is a few updates after the sounds that used it stopped. Ignored for an
    // index that is not a lent slot.
    void Lend(std::size_t index, const SoundClip* clip) noexcept;
    void Recall(std::size_t index) noexcept;

    // Null until decoded. The pointer stays valid for the life of the store, except for a
    // lent slot, whose pointer is the lender's.
    [[nodiscard]] const SoundClip* Get(std::size_t index) const noexcept;
    [[nodiscard]] State StateOf(std::size_t index) const noexcept;
    // Blocks until every clip is ready or failed. For tests and loading screens.
    void Wait();

private:
    struct Entry {
        std::string path;
        SoundClip clip;
        std::atomic<const SoundClip*> lent{nullptr};
        bool is_lent = false;
        std::atomic<State> state{State::Pending};
    };
    void DecodeAll(const std::atomic<bool>& stop);

    std::unique_ptr<Entry[]> m_entries;
    std::size_t m_count = 0;
    SoundClipDecoder m_decoder;
    std::atomic<bool> m_stop{false};
    std::thread m_worker;
};

} // namespace Luminumbra::Client::Audio
