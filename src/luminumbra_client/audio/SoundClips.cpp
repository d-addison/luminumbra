#include "audio/SoundClips.h"

#include "audio/LoudnessMeter.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Luminumbra::Client::Audio {

void SoundClip::Pack() {
    float loudest = 0.0f;
    for (const float sample : samples)
        loudest = std::max(loudest, std::abs(sample));
    if (loudest < 1e-20f)
        return;
    step = loudest / 32'767.0f;
    packed.reserve(samples.size());
    for (const float sample : samples)
        packed.push_back(static_cast<std::int16_t>(std::lround(sample / step)));
    std::vector<float>().swap(samples); // Frees the memory; assigning would keep it.
}

SoundClipStore::SoundClipStore(std::vector<std::string> paths, SoundClipDecoder decoder)
    : m_entries(std::make_unique<Entry[]>(paths.size()))
    , m_count(paths.size())
    , m_decoder(std::move(decoder)) {
    for (std::size_t i = 0; i < m_count; ++i) {
        m_entries[i].path = std::move(paths[i]);
        m_entries[i].is_lent = IsLentPath(m_entries[i].path);
        // Failed, not pending: nothing waits for a slot that nobody has lent yet.
        if (m_entries[i].is_lent)
            m_entries[i].state.store(State::Failed, std::memory_order_relaxed);
    }
    if (m_count > 0)
        m_worker = std::thread([this] { DecodeAll(m_stop); });
}

SoundClipStore::~SoundClipStore() {
    m_stop.store(true, std::memory_order_relaxed);
    if (m_worker.joinable())
        m_worker.join();
}

void SoundClipStore::DecodeAll(const std::atomic<bool>& stop) {
    for (std::size_t i = 0; i < m_count && !stop.load(std::memory_order_relaxed); ++i) {
        Entry& entry = m_entries[i];
        if (entry.is_lent)
            continue;
        SoundClip clip;
        bool ok = false;
        try {
            ok = m_decoder && m_decoder(entry.path, clip);
        } catch (...) {
            ok = false; // One bad file must not take the game down.
        }
        ok = ok && (clip.channels == 1 || clip.channels == 2) && clip.Frames() > 1 &&
             std::ranges::all_of(clip.samples, [](float s) { return std::isfinite(s); });
        if (ok) {
            const auto momentary = WindowLoudness(clip.samples, clip.channels, 19'200, 4'800);
            clip.peak_lufs = static_cast<float>(*std::ranges::max_element(momentary));
            clip.mean_lufs = static_cast<float>(
                WindowLoudness(clip.samples, clip.channels, clip.Frames(), clip.Frames()).front());
            clip.Pack();
            entry.clip = std::move(clip);
        }
        entry.state.store(ok ? State::Ready : State::Failed, std::memory_order_release);
        entry.state.notify_all();
    }
}

void SoundClipStore::Lend(std::size_t index, const SoundClip* clip) noexcept {
    if (index >= m_count || !m_entries[index].is_lent)
        return;
    Entry& entry = m_entries[index];
    entry.lent.store(clip, std::memory_order_relaxed);
    entry.state.store(clip ? State::Ready : State::Failed, std::memory_order_release);
}

void SoundClipStore::Recall(std::size_t index) noexcept {
    if (index >= m_count || !m_entries[index].is_lent)
        return;
    Entry& entry = m_entries[index];
    entry.state.store(State::Failed, std::memory_order_release);
    entry.lent.store(nullptr, std::memory_order_relaxed);
}

const SoundClip* SoundClipStore::Get(std::size_t index) const noexcept {
    if (StateOf(index) != State::Ready)
        return nullptr;
    const Entry& entry = m_entries[index];
    return entry.is_lent ? entry.lent.load(std::memory_order_relaxed) : &entry.clip;
}

SoundClipStore::State SoundClipStore::StateOf(std::size_t index) const noexcept {
    return index < m_count ? m_entries[index].state.load(std::memory_order_acquire) : State::Failed;
}

void SoundClipStore::Wait() {
    for (std::size_t i = 0; i < m_count; ++i)
        m_entries[i].state.wait(State::Pending, std::memory_order_acquire);
}

} // namespace Luminumbra::Client::Audio
