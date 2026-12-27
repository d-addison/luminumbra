#include "audio/VoiceTakeChooser.h"

#include <utility>

namespace Luminumbra::Client::Audio {

namespace {
// SplitMix64: small, well mixed, and the same on every platform.
std::uint64_t SplitMix(std::uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
} // namespace

std::string VoiceTakeChooser::Key(std::string_view a, std::string_view b, std::string_view c) {
    // A separator no id or mask holds (ids are [a-z0-9_]) keeps ("ab","c") apart from ("a","bc").
    std::string key;
    key.reserve(a.size() + b.size() + c.size() + 2);
    key.append(a).push_back('\x1f');
    key.append(b).push_back('\x1f');
    key.append(c);
    return key;
}

VoiceTakeChooser::VoiceTakeChooser(const VoicePackManifest& manifest,
                                   std::uint64_t seed,
                                   std::string base_mask)
    : base_mask_(std::move(base_mask))
    , state_(seed) {
    for (std::size_t i = 0; i < manifest.clips.size(); ++i) {
        const VoiceClipInfo& clip = manifest.clips[i];
        takes_[Key(clip.line, clip.mask)].push_back(Take{i, clip.feeling});
    }
}

std::uint64_t VoiceTakeChooser::Next() noexcept {
    return SplitMix(state_);
}

std::size_t VoiceTakeChooser::Below(std::size_t bound) noexcept {
    // A line has a handful of takes against 2^64 values: the modulo bias is far below anything a
    // test or a listener could see.
    return static_cast<std::size_t>(Next() % bound);
}

std::size_t VoiceTakeChooser::TakeCount(std::string_view line, std::string_view mask) const {
    if (mask.empty())
        mask = base_mask_;
    const auto found = takes_.find(Key(line, mask));
    return found == takes_.end() ? 0 : found->second.size();
}

std::optional<VoiceTakeChoice> VoiceTakeChooser::Choose(std::string_view line,
                                                        std::string_view mask,
                                                        std::string_view speaker,
                                                        std::string_view feeling) {
    if (mask.empty())
        mask = base_mask_;
    bool needs_runtime_mask = false;
    auto set = takes_.find(Key(line, mask));
    if (set == takes_.end() && mask != base_mask_) {
        set = takes_.find(Key(line, base_mask_));
        needs_runtime_mask = set != takes_.end();
    }
    if (set == takes_.end())
        return std::nullopt;
    const std::vector<Take>& all = set->second;

    // The history is per speaker, line and the mask that was asked for.
    const std::string memory = Key(speaker, line, mask);
    const auto previous = last_.find(memory);

    std::vector<const Take*> pool;
    pool.reserve(all.size());
    for (const Take& take : all)
        if (all.size() < 2 || previous == last_.end() || take.clip != previous->second)
            pool.push_back(&take);
    if (!feeling.empty()) {
        std::vector<const Take*> matching;
        for (const Take* take : pool)
            if (take->feeling == feeling)
                matching.push_back(take);
        if (!matching.empty())
            pool = std::move(matching);
    }

    const std::size_t clip = pool[Below(pool.size())]->clip;
    if (previous == last_.end() && last_.size() >= kVoiceTakeHistoryMax)
        last_.clear();
    last_[memory] = clip;
    return VoiceTakeChoice{clip, needs_runtime_mask};
}

} // namespace Luminumbra::Client::Audio
