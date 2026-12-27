#pragma once

// Plays spoken lines of a voice pack through the sound mixer and reports, every update, what
// each line asks of the game: channel values, events, caption words (see SpeechClock).
//
//   Say          any thread; queues a request
//   Update       the control thread, once per game update, after the mixer's own calls
//
// No second player: the sound is an event of the mixer (SpeechSound.h), so voice limits, the
// Dialogue bus, ducking and loudness are the engine's. Loading a line decodes it, which the
// game loop must not do, so a worker thread loads (config.worker); with no worker, Update
// loads, which is for tests. The clock of a line is the mixer's audio position.
//
// Nothing here knows a speaker, a word or a language. A speaker is a number the caller
// gives; text comes from the pack's caption table by the key in the performance file.

#include "audio/SoundMixer.h"
#include "audio/SpeechClock.h"
#include "audio/SpeechSound.h"
#include "audio/VoiceMaskFilter.h"
#include "audio/VoicePackStore.h"

#include <glm/vec3.hpp>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Client::Audio {

// Caption text by key, from the pack's `text/<locale>.json`.
struct VoiceCaptionTable {
    std::unordered_map<std::string, std::string> strings;
};
// Empty when the text is refused (wrong schema, over the limits shared with the pack tool).
[[nodiscard]] std::optional<VoiceCaptionTable> ParseVoiceCaptions(std::string_view json_text,
                                                                  std::string_view locale);

struct SpeechRequest {
    std::size_t clip = 0;      // Index in the pack manifest (VoicePackStore::Find).
    std::uint64_t speaker = 0; // A new line stops the same speaker's earlier one.
    glm::vec3 position{0.0f};
    std::uint64_t event_id = 0; // As SoundRequest::event_id.
    // Set when the clip is the base rendering of a line asked for in a mask the pack has no clip of
    // (VoiceTakeChoice::needs_runtime_mask): the filter that makes it sound masked.
    std::optional<VoiceMaskFilter> mask_filter = std::nullopt;
};

struct SpeechConfig {
    bool worker = true;
    std::size_t max_waiting = 16; // Requests queued or loaded but not yet started.
};

// A caption that starts now. `word_ms` are the reveal times of the words in the performance
// file, counted from `start_ms`; the text is split into words by the receiver.
struct SpeechCaption {
    std::uint64_t line = 0;
    std::uint64_t speaker = 0;
    std::string text;
    std::uint32_t start_ms = 0;
    std::uint32_t end_ms = 0;
    std::vector<std::uint32_t> word_ms;
};

struct SpeechLineFrame {
    std::uint64_t line = 0;
    std::uint64_t speaker = 0;
    std::size_t clip = 0;
    bool from_audio = false; // The position is the audio thread's, not the control estimate.
    // The line was cut short (a newer line of the speaker, a stolen voice, a stopped mixer):
    // `frame.finished` is set, but no event, word or caption beyond where it was fires.
    bool interrupted = false;
    SpeechFrame frame;
    // The line's performance, valid until the next Update (names of channels and events).
    const VoicePerformance* performance = nullptr;
};

struct SpeechUpdate {
    std::vector<SpeechLineFrame> lines; // Every line playing, and each line once as it ends.
    std::vector<SpeechCaption> captions;
};

struct SpeechCounters {
    std::uint64_t said = 0;
    std::uint64_t started = 0;
    std::uint64_t finished = 0;
    std::uint64_t dropped_queue_full = 0;
    std::uint64_t load_failed = 0;
    std::uint64_t no_free_slot = 0;
    std::uint64_t mixer_refused = 0; // The mixer returned no handle (limits, same event id).
    std::uint64_t interrupted = 0;   // Lines that ended before their end (also counted finished).
    std::uint64_t audio_behind = 0;  // Not started: too many recordings still in the audio thread.
};

class SpeechPlayback {
public:
    // `mixer` was built from WithSpeechSlots(...) and with a decoder that never returns
    // lent clips (SoundClipStore does not decode them). All references outlive this object.
    SpeechPlayback(SoundMixer& mixer,
                   VoicePackStore& store,
                   const SpeechSlots& slots,
                   VoiceCaptionTable captions,
                   SpeechConfig config = {});
    ~SpeechPlayback();
    SpeechPlayback(const SpeechPlayback&) = delete;
    SpeechPlayback& operator=(const SpeechPlayback&) = delete;

    // False when the queue is full.
    bool Say(const SpeechRequest& request);

    // The speaker moved: its line, if one is playing, follows. Control thread.
    void MoveSpeaker(std::uint64_t speaker, const glm::vec3& position);

    // Starts loaded lines, steps the clocks from the audio position, retires finished slots.
    [[nodiscard]] SpeechUpdate Update(float dt_s);

    [[nodiscard]] SpeechCounters Counters() const;
    [[nodiscard]] std::size_t PlayingCount() const noexcept;

    // A recording is lent to the mixer as a shared pointer; once the sound is gone it is
    // recalled and the mixer frees it by audio-block progress (SoundMixer::RecallClip), so no
    // wall time and no update count decides. If the audio thread stands still the recordings
    // pile up in the mixer; a line is not started while this many wait there.
    static constexpr std::size_t kMaxRetiredClips = 2 * kSpeechSlots;
    // A line whose sound is gone counts as played out when the last position seen, plus the
    // update's time and this slack (three audio blocks), reaches its end.
    static constexpr double kEndSlackS = 0.03;

private:
    struct Loaded {
        SpeechRequest request;
        std::shared_ptr<const VoiceClipData> data; // Null: the load failed.
    };
    enum class SlotState : std::uint8_t {
        Free,
        Playing,
        Retiring
    };
    struct Slot {
        SlotState state = SlotState::Free;
        SoundHandle handle{};
        std::uint64_t line = 0;
        std::uint64_t speaker = 0;
        std::size_t clip = 0;
        std::shared_ptr<const VoiceClipData> data;
        std::unique_ptr<SpeechClock> clock;
        SoundState sound_state{};
        double last_position_s = 0.0; // The last clock value seen, to tell a cut from an end.
    };
    enum class End : std::uint8_t {
        Natural, // Played to its end: everything left in the file fires at once.
        Cut      // Stopped here: nothing beyond the position it had.
    };

    void WorkerLoop();
    [[nodiscard]] Loaded Load(const SpeechRequest& request);
    void Begin(Loaded loaded, SpeechUpdate& out);
    void Finish(Slot& slot, SpeechUpdate& out, End how, bool stop_sound);
    void Retire(Slot& slot);
    void EmitCaption(const Slot& slot, const SpeechFrame& frame, SpeechUpdate& out) const;
    void Count(std::uint64_t SpeechCounters::*field);

    SoundMixer& m_mixer;
    VoicePackStore& m_store;
    SpeechSlots m_slots;
    VoiceCaptionTable m_captions;
    SpeechConfig m_config;

    mutable std::mutex m_mutex; // Guards the queues and the counters.
    std::condition_variable m_wake;
    std::deque<SpeechRequest> m_waiting;
    std::deque<Loaded> m_ready;
    SpeechCounters m_counters;
    bool m_stop = false;
    std::thread m_worker;

    // Control thread only.
    std::array<Slot, kSpeechSlots> m_state;
    std::uint64_t m_next_line = 1;
};

} // namespace Luminumbra::Client::Audio
