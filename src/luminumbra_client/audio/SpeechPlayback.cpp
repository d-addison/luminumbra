#include "audio/SpeechPlayback.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client::Audio {

namespace {

using Json = nlohmann::json;

// Limits shared with tools/audio/voice_pack.py.
constexpr std::string_view kLocaleSchema = "luminumbra.locale.v1";
constexpr std::size_t kMaxCaptionBytes = 240;
constexpr std::size_t kMaxCaptions = 20000;

} // namespace

std::optional<VoiceCaptionTable> ParseVoiceCaptions(std::string_view json_text,
                                                    std::string_view locale) {
    if (json_text.size() > kVoiceManifestMaxBytes)
        return std::nullopt;
    const Json document = Json::parse(json_text.begin(), json_text.end(), nullptr, false);
    if (document.is_discarded() || !document.is_object())
        return std::nullopt;
    const auto schema = document.find("schema");
    const auto name = document.find("locale");
    const auto strings = document.find("strings");
    if (schema == document.end() || !schema->is_string() ||
        schema->get<std::string>() != kLocaleSchema || name == document.end() ||
        !name->is_string() || name->get<std::string>() != locale || strings == document.end() ||
        !strings->is_object() || strings->size() > kMaxCaptions)
        return std::nullopt;
    VoiceCaptionTable table;
    for (const auto& [key, value] : strings->items()) {
        if (!value.is_string())
            return std::nullopt;
        std::string text = value.get<std::string>();
        if (text.empty() || text.size() > kMaxCaptionBytes)
            return std::nullopt;
        table.strings.emplace(key, std::move(text));
    }
    return table;
}

SpeechPlayback::SpeechPlayback(SoundMixer& mixer,
                               VoicePackStore& store,
                               const SpeechSlots& slots,
                               VoiceCaptionTable captions,
                               SpeechConfig config)
    : m_mixer(mixer)
    , m_store(store)
    , m_slots(slots)
    , m_captions(std::move(captions))
    , m_config(config) {
    if (m_config.worker)
        m_worker = std::thread([this] { WorkerLoop(); });
}

SpeechPlayback::~SpeechPlayback() {
    {
        const std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    if (m_worker.joinable())
        m_worker.join();
    // Stop the voices and hand the recordings back. The mixer keeps them alive until the audio
    // thread has moved past them, so this never waits and a stopped device cannot hang it.
    for (std::size_t i = 0; i < m_state.size(); ++i) {
        if (m_state[i].state == SlotState::Free)
            continue;
        if (m_state[i].state == SlotState::Playing)
            m_mixer.Stop(m_state[i].handle, 0.05f);
        m_mixer.RecallClip(m_slots[i].clip);
    }
}

void SpeechPlayback::Count(std::uint64_t SpeechCounters::*field) {
    const std::lock_guard lock(m_mutex);
    ++(m_counters.*field);
}

SpeechCounters SpeechPlayback::Counters() const {
    const std::lock_guard lock(m_mutex);
    return m_counters;
}

std::size_t SpeechPlayback::PlayingCount() const noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(
        m_state, [](const Slot& slot) { return slot.state == SlotState::Playing; }));
}

bool SpeechPlayback::Say(const SpeechRequest& request) {
    {
        const std::lock_guard lock(m_mutex);
        ++m_counters.said;
        if (m_waiting.size() + m_ready.size() >= m_config.max_waiting) {
            ++m_counters.dropped_queue_full;
            return false;
        }
        m_waiting.push_back(request);
    }
    m_wake.notify_one();
    return true;
}

SpeechPlayback::Loaded SpeechPlayback::Load(const SpeechRequest& request) {
    VoiceLoad load = m_store.Acquire(request.clip);
    return {request, load.status == VoiceLoadStatus::Loaded ? std::move(load.data) : nullptr};
}

void SpeechPlayback::WorkerLoop() {
    std::unique_lock lock(m_mutex);
    while (true) {
        m_wake.wait(lock, [this] { return m_stop || !m_waiting.empty(); });
        if (m_stop)
            return;
        const SpeechRequest request = m_waiting.front();
        lock.unlock();
        Loaded loaded = Load(request);
        lock.lock();
        m_waiting.pop_front();
        m_ready.push_back(std::move(loaded));
    }
}

void SpeechPlayback::MoveSpeaker(std::uint64_t speaker, const glm::vec3& position) {
    for (Slot& slot : m_state) {
        if (slot.state == SlotState::Playing && slot.speaker == speaker) {
            slot.sound_state.position = position;
            m_mixer.Set(slot.handle, slot.sound_state);
        }
    }
}

void SpeechPlayback::Retire(Slot& slot) {
    slot.state = SlotState::Retiring;
    slot.clock.reset();
}

void SpeechPlayback::EmitCaption(const Slot& slot,
                                 const SpeechFrame& frame,
                                 SpeechUpdate& out) const {
    if (!frame.caption_started)
        return;
    const VoicePerformance& perf = slot.data->performance;
    const auto text = m_captions.strings.find(perf.text_key);
    if (text == m_captions.strings.end())
        return;
    SpeechCaption caption;
    caption.line = slot.line;
    caption.speaker = slot.speaker;
    caption.text = text->second;
    caption.start_ms = perf.caption_start_ms;
    caption.end_ms = perf.caption_end_ms;
    for (const VoicePerfWord& word : perf.words)
        caption.word_ms.push_back(
            word.start_ms > perf.caption_start_ms ? word.start_ms - perf.caption_start_ms : 0u);
    out.captions.push_back(std::move(caption));
}

void SpeechPlayback::Finish(Slot& slot, SpeechUpdate& out, End how, bool stop_sound) {
    if (stop_sound)
        m_mixer.Stop(slot.handle, 0.05f);
    // A line that played out has its last frame at its end, so the words and the mouth do not
    // stop short of what the file says. A line that was cut ends where it was: the events,
    // words and caption after that point never happen.
    const bool cut = how == End::Cut;
    const double end_s =
        cut ? slot.clock->Advance(0.0).position_s : slot.data->performance.duration_ms / 1000.0;
    SpeechLineFrame line;
    line.line = slot.line;
    line.speaker = slot.speaker;
    line.clip = slot.clip;
    line.interrupted = cut;
    line.frame = slot.clock->Advance(end_s);
    line.frame.finished = true;
    line.performance = &slot.data->performance;
    // A hitch can put the first crossing of the caption start into this very frame.
    EmitCaption(slot, line.frame, out);
    out.lines.push_back(std::move(line));
    Count(&SpeechCounters::finished);
    if (cut)
        Count(&SpeechCounters::interrupted);
    Retire(slot);
}

void SpeechPlayback::Begin(Loaded loaded, SpeechUpdate& out) {
    if (!loaded.data) {
        Count(&SpeechCounters::load_failed);
        return;
    }
    // A free slot first: with none, the speaker's earlier line is left as it is.
    std::size_t index = m_state.size();
    for (std::size_t i = 0; i < m_state.size(); ++i) {
        if (m_state[i].state == SlotState::Free) {
            index = i;
            break;
        }
    }
    if (index == m_state.size()) {
        Count(&SpeechCounters::no_free_slot);
        return;
    }
    if (m_mixer.RetiredClips() >= kMaxRetiredClips) {
        Count(&SpeechCounters::audio_behind);
        return;
    }
    // One voice per speaker: a new line ends that speaker's earlier one.
    for (Slot& other : m_state)
        if (other.state == SlotState::Playing && other.speaker == loaded.request.speaker)
            Finish(other, out, End::Cut, true);
    Slot& slot = m_state[index];
    // The mixer holds a share of the whole line until the audio thread is past it.
    m_mixer.LendClip(m_slots[index].clip,
                     std::shared_ptr<const SoundClip>(loaded.data, &loaded.data->clip));
    SoundRequest request;
    request.event = m_slots[index].event;
    request.state.position = loaded.request.position;
    request.state.gain_db = static_cast<float>(loaded.data->performance.gain_cdb) / 100.0f;
    request.event_id = loaded.request.event_id;
    if (loaded.request.mask_filter)
        ApplyVoiceMaskFilter(*loaded.request.mask_filter, request.state);
    const SoundHandle handle = m_mixer.Play(request);
    if (!handle) {
        m_mixer.RecallClip(m_slots[index].clip);
        Count(&SpeechCounters::mixer_refused);
        return;
    }
    slot.state = SlotState::Playing;
    slot.handle = handle;
    slot.line = m_next_line++;
    slot.speaker = loaded.request.speaker;
    slot.clip = loaded.request.clip;
    slot.data = std::move(loaded.data);
    slot.clock = std::make_unique<SpeechClock>(slot.data->performance);
    slot.sound_state = request.state;
    slot.last_position_s = 0.0;
    Count(&SpeechCounters::started);
}

SpeechUpdate SpeechPlayback::Update(float dt_s) {
    SpeechUpdate out;
    if (!m_config.worker) {
        std::deque<SpeechRequest> waiting;
        {
            const std::lock_guard lock(m_mutex);
            waiting.swap(m_waiting);
        }
        for (const SpeechRequest& request : waiting) {
            Loaded loaded = Load(request);
            const std::lock_guard lock(m_mutex);
            m_ready.push_back(std::move(loaded));
        }
    }
    std::deque<Loaded> ready;
    {
        const std::lock_guard lock(m_mutex);
        ready.swap(m_ready);
    }
    // A line whose sound is gone gives its recording back; the slot is free from here on.
    for (Slot& slot : m_state) {
        // IsPlaying is false for a sound that fades out; the clock exists until it is gone.
        if (slot.state != SlotState::Retiring || m_mixer.PlayClock(slot.handle))
            continue;
        const auto index = static_cast<std::size_t>(&slot - m_state.data());
        m_mixer.RecallClip(m_slots[index].clip);
        slot.data.reset();
        slot.state = SlotState::Free;
    }
    for (Loaded& loaded : ready)
        Begin(std::move(loaded), out);

    for (Slot& slot : m_state) {
        if (slot.state != SlotState::Playing)
            continue;
        const auto clock = m_mixer.PlayClock(slot.handle);
        if (!clock) {
            // The mixer let it go. Played out when the last position seen was within this
            // update's line-time step of the end; anything earlier was a cut (a stolen voice, a
            // stop).
            const double end_s = slot.data->performance.duration_ms / 1000.0;
            const double step_s = static_cast<double>(dt_s) * slot.sound_state.pitch;
            const bool played_out = slot.last_position_s + step_s + kEndSlackS >= end_s;
            Finish(slot, out, played_out ? End::Natural : End::Cut, false);
            continue;
        }
        slot.last_position_s = std::max(slot.last_position_s, clock->seconds);
        SpeechLineFrame line;
        line.line = slot.line;
        line.speaker = slot.speaker;
        line.clip = slot.clip;
        line.from_audio = clock->from_audio;
        line.frame = slot.clock->Advance(clock->seconds);
        // The mixer still holds the voice (the audio position can reach the final frame one or two
        // blocks before the mixer drops the sound). Finish() alone marks a line finished, once.
        line.frame.finished = false;
        line.performance = &slot.data->performance;
        EmitCaption(slot, line.frame, out);
        out.lines.push_back(std::move(line));
    }
    return out;
}

} // namespace Luminumbra::Client::Audio
