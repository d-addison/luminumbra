#pragma once

// Picks which recorded take of a line plays. A line can have several takes (clips that share a
// voice, a `line` and a mask); two voices may speak the same line id and their takes never mix. The
// chooser never plays the take a speaker played last for that voice and line (when another exists),
// prefers a take whose feeling matches the one asked for, and otherwise picks at random. The random
// numbers come from a seed the caller gives, so a replay with the same seed and the same requests
// picks the same takes. Mask variants are separate sets, not takes of the bare line. The chooser
// knows no language: lines, masks, speakers and feelings are strings from the pack.
//
// Not thread safe: call it from the thread that issues speech requests. Rules and limits:
// docs/audio-voice-packs.md.

#include "audio/VoicePackStore.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Client::Audio {

// Entries of "who played what last" kept. When the table is full the entry that was added first is
// dropped: the worst result is one repeated take for that speaker, never a refused line.
inline constexpr std::size_t kVoiceTakeHistoryMax = 4096;

struct VoiceTakeChoice {
    std::size_t clip = 0; // Index into VoicePackManifest::clips.
    // True when the pack has no clip rendered with the asked mask for this line and a take of the
    // base rendering was chosen instead: the caller applies the runtime mask filter to it.
    bool needs_runtime_mask = false;
};

class VoiceTakeChooser {
public:
    // `base_mask` names the clips the runtime mask filter starts from: the pack's unmasked
    // rendering. Empty means clips without a mask. A request with no mask asks for it.
    VoiceTakeChooser(const VoicePackManifest& manifest,
                     std::uint64_t seed,
                     std::string base_mask = {});

    // `voice` is the pack voice that speaks the line (VoiceClipInfo::voice); only that voice's
    // clips are takes. `mask` and `feeling` may be empty (base rendering, any feeling). Empty
    // result: the voice has no clip of that line at all. Remembers the choice as `speaker`'s last
    // for this voice, line and mask.
    [[nodiscard]] std::optional<VoiceTakeChoice> Choose(std::string_view voice,
                                                        std::string_view line,
                                                        std::string_view mask,
                                                        std::string_view speaker,
                                                        std::string_view feeling = {});

    // How many takes a voice has of a line in a mask (0 for none).
    [[nodiscard]] std::size_t
    TakeCount(std::string_view voice, std::string_view line, std::string_view mask) const;

private:
    struct Take {
        std::size_t clip = 0;
        std::string feeling;
    };
    [[nodiscard]] std::uint64_t Next() noexcept;
    [[nodiscard]] std::size_t Below(std::size_t bound) noexcept;
    static std::string Key(std::initializer_list<std::string_view> parts);

    std::unordered_map<std::string, std::vector<Take>> takes_; // voice + line + mask -> takes
    std::unordered_map<std::string, std::size_t> last_; // speaker + voice + line + mask -> clip
    std::deque<std::string> last_order_;                // keys of last_, oldest first
    std::string base_mask_;
    std::uint64_t state_;
};

} // namespace Luminumbra::Client::Audio
