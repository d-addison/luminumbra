#pragma once

// Accessibility policy model: UI/text scaling bounds, reduced-motion and
// camera-shake clamping, colour-blind-safe Theme palettes with WCAG contrast
// verification, bounded subtitle/caption queue, and rebindable control checks.
// Header-only and GL-free so both the client and unit tests share one contract.

#include "Theme.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Client::UI {

inline constexpr float kMinUiScale = 0.5f;
inline constexpr float kMaxUiScale = 2.5f;
inline constexpr float kDefaultUiScale = 1.0f;

inline constexpr float kMinTextScale = 0.75f;
inline constexpr float kMaxTextScale = 2.0f;
inline constexpr float kDefaultTextScale = 1.0f;

inline constexpr float kMinCameraShakeScale = 0.0f;
inline constexpr float kMaxCameraShakeScale = 1.0f;
inline constexpr float kDefaultCameraShakeScale = 1.0f;

inline constexpr float kMinSubtitleScale = 0.75f;
inline constexpr float kMaxSubtitleScale = 2.0f;
inline constexpr float kDefaultSubtitleScale = 1.0f;

inline constexpr double kWcagAaNormalTextContrast = 4.5;
inline constexpr double kWcagAaUiComponentContrast = 3.0;

inline constexpr std::size_t kDefaultMaxActiveSubtitles = 4u;
inline constexpr std::size_t kHardMaxActiveSubtitles = 8u;
inline constexpr std::size_t kMaxSubtitleTextBytes = 240u;
inline constexpr std::size_t kMaxSubtitleSpeakerBytes = 48u;
inline constexpr double kMinSubtitleDurationS = 1.0;
inline constexpr double kMaxSubtitleDurationS = 12.0;

enum class ColorVisionPalette : std::uint8_t {
    Default = 0,
    Protanopia,
    Deuteranopia,
    Tritanopia,
};

inline std::string_view ColorVisionPaletteId(ColorVisionPalette mode) {
    switch (mode) {
        case ColorVisionPalette::Default:
            return "default";
        case ColorVisionPalette::Protanopia:
            return "protanopia";
        case ColorVisionPalette::Deuteranopia:
            return "deuteranopia";
        case ColorVisionPalette::Tritanopia:
            return "tritanopia";
        default:
            return "default";
    }
}

inline bool ParseColorVisionPalette(std::string_view value, ColorVisionPalette& out) {
    if (value == "default") {
        out = ColorVisionPalette::Default;
        return true;
    }
    if (value == "protanopia") {
        out = ColorVisionPalette::Protanopia;
        return true;
    }
    if (value == "deuteranopia") {
        out = ColorVisionPalette::Deuteranopia;
        return true;
    }
    if (value == "tritanopia") {
        out = ColorVisionPalette::Tritanopia;
        return true;
    }
    return false;
}

inline float ClampScaleValue(float value, float low, float high, float fallback) {
    if (!std::isfinite(value)) {
        return fallback;
    }
    return std::clamp(value, low, high);
}

inline float ClampUiScale(float value) {
    return ClampScaleValue(value, kMinUiScale, kMaxUiScale, kDefaultUiScale);
}

inline float ClampTextScale(float value) {
    return ClampScaleValue(value, kMinTextScale, kMaxTextScale, kDefaultTextScale);
}

inline float ClampCameraShakeScale(float value) {
    return ClampScaleValue(value, kMinCameraShakeScale, kMaxCameraShakeScale, 0.0f);
}

inline float ClampSubtitleScale(float value) {
    return ClampScaleValue(value, kMinSubtitleScale, kMaxSubtitleScale, kDefaultSubtitleScale);
}

struct RgbColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

inline int HexDigitValue(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

inline bool ParseHexColor(std::string_view hex, RgbColor& out) {
    if (hex.size() != 7u || hex[0] != '#') {
        return false;
    }
    const int r_hi = HexDigitValue(hex[1]);
    const int r_lo = HexDigitValue(hex[2]);
    const int g_hi = HexDigitValue(hex[3]);
    const int g_lo = HexDigitValue(hex[4]);
    const int b_hi = HexDigitValue(hex[5]);
    const int b_lo = HexDigitValue(hex[6]);
    if (r_hi < 0 || r_lo < 0 || g_hi < 0 || g_lo < 0 || b_hi < 0 || b_lo < 0) {
        return false;
    }
    out.r = static_cast<float>(r_hi * 16 + r_lo) / 255.0f;
    out.g = static_cast<float>(g_hi * 16 + g_lo) / 255.0f;
    out.b = static_cast<float>(b_hi * 16 + b_lo) / 255.0f;
    return true;
}

inline float SrgbChannelToLinear(float channel) {
    const float clamped = std::clamp(channel, 0.0f, 1.0f);
    if (clamped <= 0.04045f) {
        return clamped / 12.92f;
    }
    return std::pow((clamped + 0.055f) / 1.055f, 2.4f);
}

inline float LinearChannelToSrgb(float channel) {
    const float clamped = std::clamp(channel, 0.0f, 1.0f);
    if (clamped <= 0.0031308f) {
        return clamped * 12.92f;
    }
    return 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
}

inline double RelativeLuminance(const RgbColor& color) {
    const double r = static_cast<double>(SrgbChannelToLinear(color.r));
    const double g = static_cast<double>(SrgbChannelToLinear(color.g));
    const double b = static_cast<double>(SrgbChannelToLinear(color.b));
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}

inline double ContrastRatio(const RgbColor& first, const RgbColor& second) {
    const double lum_a = RelativeLuminance(first);
    const double lum_b = RelativeLuminance(second);
    const double lighter = lum_a > lum_b ? lum_a : lum_b;
    const double darker = lum_a > lum_b ? lum_b : lum_a;
    return (lighter + 0.05) / (darker + 0.05);
}

// Vienot linear-RGB color vision deficiency simulation matrices.
inline RgbColor SimulateColorVision(const RgbColor& srgb, ColorVisionPalette mode) {
    if (mode == ColorVisionPalette::Default) {
        return srgb;
    }
    const float r = SrgbChannelToLinear(srgb.r);
    const float g = SrgbChannelToLinear(srgb.g);
    const float b = SrgbChannelToLinear(srgb.b);
    float sr = r;
    float sg = g;
    float sb = b;
    switch (mode) {
        case ColorVisionPalette::Protanopia:
            sr = 0.152286f * r + 1.052583f * g - 0.204868f * b;
            sg = 0.114503f * r + 0.786281f * g + 0.099216f * b;
            sb = -0.003882f * r - 0.048116f * g + 1.051998f * b;
            break;
        case ColorVisionPalette::Deuteranopia:
            sr = 0.367322f * r + 0.860646f * g - 0.227968f * b;
            sg = 0.280085f * r + 0.672501f * g + 0.047413f * b;
            sb = -0.011820f * r + 0.042940f * g + 0.968881f * b;
            break;
        case ColorVisionPalette::Tritanopia:
            sr = 1.255528f * r - 0.076749f * g - 0.178779f * b;
            sg = -0.078411f * r + 0.930809f * g + 0.147602f * b;
            sb = 0.004733f * r + 0.691367f * g + 0.303900f * b;
            break;
        case ColorVisionPalette::Default:
            break;
    }
    return RgbColor{
        .r = LinearChannelToSrgb(sr),
        .g = LinearChannelToSrgb(sg),
        .b = LinearChannelToSrgb(sb),
    };
}

inline double ColorDistanceSrgb(const RgbColor& first, const RgbColor& second) {
    const double dr = static_cast<double>(first.r) - static_cast<double>(second.r);
    const double dg = static_cast<double>(first.g) - static_cast<double>(second.g);
    const double db = static_cast<double>(first.b) - static_cast<double>(second.b);
    return std::sqrt(dr * dr + dg * dg + db * db);
}

inline Theme
BuildAccessibleTheme(const Theme& base, ColorVisionPalette palette, bool high_contrast) {
    Theme themed = base;
    switch (palette) {
        case ColorVisionPalette::Protanopia:
            // Blue / amber pair remains strongly separable without red-cone input.
            themed.colors["accent"] = "#56b4e9";
            themed.colors["highlight"] = "#f0c850";
            themed.colors["inverse"] = "#0b1924";
            themed.colors["rail"] = "#6a95ad";
            themed.colors["rule"] = "#5f7484";
            break;
        case ColorVisionPalette::Deuteranopia:
            // Sky-blue / warm gold pair avoids red-green confusion.
            themed.colors["accent"] = "#6cb6ff";
            themed.colors["highlight"] = "#f5bd42";
            themed.colors["inverse"] = "#0a1c2e";
            themed.colors["rail"] = "#6b92b5";
            themed.colors["rule"] = "#647687";
            break;
        case ColorVisionPalette::Tritanopia:
            // Teal-cyan / coral-rose pair avoids blue-yellow confusion.
            themed.colors["accent"] = "#4ce0d2";
            themed.colors["highlight"] = "#ff7d91";
            themed.colors["inverse"] = "#062124";
            themed.colors["rail"] = "#5ea3a0";
            themed.colors["rule"] = "#826b73";
            break;
        case ColorVisionPalette::Default:
            break;
    }
    if (high_contrast) {
        themed.colors["ink"] = "#ffffff";
        themed.colors["muted"] = "#e8ecef";
        themed.colors["paper"] = "#05090a";
        themed.colors["panel"] = "#0c1416";
        themed.colors["field"] = "#162426";
        themed.colors["hover"] = "#203437";
        themed.colors["inverse"] = "#05090a";
    }
    return themed;
}

inline bool
VerifyThemeContrast(const Theme& theme, double& lowest_ratio_out, std::string& failing_pair) {
    struct ContrastPair {
        const char* fg;
        const char* bg;
        double minimum;
    };
    static constexpr std::array<ContrastPair, 6> kRequiredPairs = {{
        {"ink", "paper", kWcagAaNormalTextContrast},
        {"ink", "panel", kWcagAaNormalTextContrast},
        {"muted", "paper", kWcagAaNormalTextContrast},
        {"inverse", "accent", kWcagAaNormalTextContrast},
        {"inverse", "highlight", kWcagAaNormalTextContrast},
        {"accent", "paper", kWcagAaUiComponentContrast},
    }};

    lowest_ratio_out = 21.0;
    failing_pair.clear();

    for (const auto& pair : kRequiredPairs) {
        const auto fg_it = theme.colors.find(pair.fg);
        const auto bg_it = theme.colors.find(pair.bg);
        if (fg_it == theme.colors.end() || bg_it == theme.colors.end()) {
            failing_pair = std::string(pair.fg) + "/" + pair.bg + " (missing role)";
            lowest_ratio_out = 0.0;
            return false;
        }
        RgbColor fg_color;
        RgbColor bg_color;
        if (!ParseHexColor(fg_it->second, fg_color) || !ParseHexColor(bg_it->second, bg_color)) {
            failing_pair = std::string(pair.fg) + "/" + pair.bg + " (invalid hex)";
            lowest_ratio_out = 0.0;
            return false;
        }
        const double ratio = ContrastRatio(fg_color, bg_color);
        if (ratio < lowest_ratio_out) {
            lowest_ratio_out = ratio;
        }
        if (ratio < pair.minimum) {
            failing_pair = std::string(pair.fg) + "/" + pair.bg;
            return false;
        }
    }
    return true;
}

struct AccessibilitySettings {
    std::string locale = "en-US";
    float ui_scale = kDefaultUiScale;
    float text_scale = kDefaultTextScale;
    bool high_contrast = false;
    bool reduced_motion = false;
    float camera_shake_scale = kDefaultCameraShakeScale;
    ColorVisionPalette palette = ColorVisionPalette::Default;
    bool subtitles_enabled = true;
    float subtitle_scale = kDefaultSubtitleScale;
    bool subtitle_speaker_labels = true;
    bool subtitle_background = true;
    bool pseudo_locale = false;

    void Normalize() {
        ui_scale = ClampUiScale(ui_scale);
        text_scale = ClampTextScale(text_scale);
        camera_shake_scale = ClampCameraShakeScale(camera_shake_scale);
        subtitle_scale = ClampSubtitleScale(subtitle_scale);
        if (locale.empty()) {
            locale = "en-US";
        }
        if (palette != ColorVisionPalette::Default && palette != ColorVisionPalette::Protanopia &&
            palette != ColorVisionPalette::Deuteranopia &&
            palette != ColorVisionPalette::Tritanopia) {
            palette = ColorVisionPalette::Default;
        }
    }

    float EffectiveCameraShakeScale() const {
        if (reduced_motion) {
            return 0.0f;
        }
        return ClampCameraShakeScale(camera_shake_scale);
    }
};

enum class CueCategory : std::uint8_t {
    Dialogue = 0,
    Wildlife,
    Weather,
    Interaction,
    Alert,
    Ambient,
};

inline std::string_view CueCategoryLabel(CueCategory category) {
    switch (category) {
        case CueCategory::Dialogue:
            return "Dialogue";
        case CueCategory::Wildlife:
            return "Wildlife";
        case CueCategory::Weather:
            return "Weather";
        case CueCategory::Interaction:
            return "Interaction";
        case CueCategory::Alert:
            return "Alert";
        case CueCategory::Ambient:
            return "Ambient";
        default:
            return "Ambient";
    }
}

inline std::string SanitizeSingleLineUtf8(std::string_view text, std::size_t max_bytes) {
    std::string cleaned;
    cleaned.reserve((std::min)(text.size(), max_bytes));
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t char_len = 1u;
        if ((lead & 0x80u) == 0u) {
            char_len = 1u;
        } else if ((lead & 0xE0u) == 0xC0u) {
            char_len = 2u;
        } else if ((lead & 0xF0u) == 0xE0u) {
            char_len = 3u;
        } else if ((lead & 0xF8u) == 0xF0u) {
            char_len = 4u;
        }
        if (i + char_len > text.size() || cleaned.size() + char_len > max_bytes) {
            break;
        }
        if (char_len == 1u && (lead < 0x20u || lead == 0x7Fu)) {
            if (cleaned.empty() || cleaned.back() != ' ') {
                cleaned.push_back(' ');
            }
            ++i;
            continue;
        }
        cleaned.append(text.substr(i, char_len));
        i += char_len;
    }
    while (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    const std::size_t first_non_space = cleaned.find_first_not_of(' ');
    if (first_non_space == std::string::npos) {
        return {};
    }
    return first_non_space == 0u ? cleaned : cleaned.substr(first_non_space);
}

struct SubtitleCue {
    std::uint64_t id = 0;
    CueCategory category = CueCategory::Ambient;
    std::string speaker;
    std::string text;
    double duration_s = 3.0;
    double remaining_s = 3.0;
    int priority = 0;
    // Optional word timing: the age (seconds since the cue began) at which each word of `text`
    // appears, never decreasing. Empty means the whole text shows at once, which is how every cue
    // behaved before timing existed.
    std::vector<double> word_reveal_s;
};

// Number of words: runs of characters between spaces.
inline std::size_t SubtitleWordCount(const SubtitleCue& cue) {
    std::size_t words = 0u;
    bool in_word = false;
    for (const char c : cue.text) {
        const bool word_char = c != ' ';
        words += (word_char && !in_word) ? 1u : 0u;
        in_word = word_char;
    }
    return words;
}

// The part of the text to show now. Untimed cues show everything. Timed cues show the words whose
// reveal time has been reached, in order. Words without a timing entry appear together with the
// last timed one.
inline std::string SubtitleVisibleText(const SubtitleCue& cue) {
    if (cue.word_reveal_s.empty()) {
        return cue.text;
    }
    const double age = cue.duration_s - cue.remaining_s;
    std::size_t shown = 0u;
    while (shown < cue.word_reveal_s.size() && cue.word_reveal_s[shown] <= age) {
        ++shown;
    }
    if (shown == cue.word_reveal_s.size()) {
        return cue.text;
    }
    std::size_t end = 0u;
    for (std::size_t seen = 0u; seen < shown; ++seen) {
        const std::size_t start = cue.text.find_first_not_of(' ', end);
        if (start == std::string::npos) {
            return cue.text;
        }
        const std::size_t space = cue.text.find(' ', start);
        end = space == std::string::npos ? cue.text.size() : space;
    }
    return cue.text.substr(0u, end);
}

inline std::string FormatSubtitleCue(const SubtitleCue& cue, bool include_speaker) {
    std::string out;
    out.push_back('[');
    out.append(CueCategoryLabel(cue.category));
    out.append("] ");
    if (include_speaker && !cue.speaker.empty()) {
        out.append(cue.speaker);
        out.append(": ");
    }
    out.append(SubtitleVisibleText(cue));
    return out;
}

class SubtitleQueue {
public:
    explicit SubtitleQueue(std::size_t max_active = kDefaultMaxActiveSubtitles)
        : m_max_active(std::clamp(max_active, std::size_t{1u}, kHardMaxActiveSubtitles)) {}

    std::uint64_t Push(CueCategory category,
                       std::string_view speaker,
                       std::string_view text,
                       double duration_s,
                       int priority = 0) {
        return PushCue(category, speaker, text, duration_s, {}, priority);
    }

    // A cue whose words appear at the given ages (seconds after the cue starts). It lasts exactly
    // `window_s` (at most kMaxSubtitleDurationS, no minimum) so it never outlives the audio it
    // captions. A non-positive or non-finite window is refused. Times are clamped into the window
    // and made non-decreasing; with no times the cue is shown whole, for the window.
    std::uint64_t PushTimed(CueCategory category,
                            std::string_view speaker,
                            std::string_view text,
                            double window_s,
                            std::vector<double> word_reveal_s,
                            int priority = 0) {
        if (!std::isfinite(window_s) || window_s <= 0.0) {
            return 0;
        }
        const double window = (std::min)(window_s, kMaxSubtitleDurationS);
        double previous = 0.0;
        for (double& at : word_reveal_s) {
            at = std::isfinite(at) ? std::clamp(at, previous, window) : previous;
            previous = at;
        }
        return PushCue(category,
                       speaker,
                       text,
                       window,
                       std::move(word_reveal_s),
                       priority,
                       /*timed=*/true);
    }

    void Advance(double dt_s) {
        if (!std::isfinite(dt_s) || dt_s <= 0.0) {
            return;
        }
        std::vector<SubtitleCue> kept;
        kept.reserve(m_active.size());
        for (auto& cue : m_active) {
            cue.remaining_s -= dt_s;
            if (cue.remaining_s > 0.0) {
                kept.push_back(std::move(cue));
            }
        }
        m_active = std::move(kept);
    }

    void Clear() {
        m_active.clear();
    }

    std::size_t Capacity() const {
        return m_max_active;
    }

    const std::vector<SubtitleCue>& ActiveCues() const {
        return m_active;
    }

private:
    std::uint64_t PushCue(CueCategory category,
                          std::string_view speaker,
                          std::string_view text,
                          double duration_s,
                          std::vector<double> word_reveal_s,
                          int priority,
                          bool timed = false) {
        const std::string sanitized_text = SanitizeSingleLineUtf8(text, kMaxSubtitleTextBytes);
        if (sanitized_text.empty()) {
            return 0;
        }
        const std::string sanitized_speaker =
            SanitizeSingleLineUtf8(speaker, kMaxSubtitleSpeakerBytes);
        const double safe_duration =
            timed ? duration_s
                  : (std::isfinite(duration_s)
                         ? std::clamp(duration_s, kMinSubtitleDurationS, kMaxSubtitleDurationS)
                         : 3.0);
        if (m_active.size() >= m_max_active) {
            std::size_t evict_index = 0;
            for (std::size_t i = 1; i < m_active.size(); ++i) {
                const bool lower_priority = m_active[i].priority < m_active[evict_index].priority;
                const bool same_priority_older =
                    m_active[i].priority == m_active[evict_index].priority &&
                    m_active[i].id < m_active[evict_index].id;
                if (lower_priority || same_priority_older) {
                    evict_index = i;
                }
            }
            if (priority < m_active[evict_index].priority) {
                return 0;
            }
            m_active.erase(m_active.begin() + static_cast<std::ptrdiff_t>(evict_index));
        }

        const std::uint64_t assigned_id = ++m_next_id;
        m_active.push_back(SubtitleCue{
            .id = assigned_id,
            .category = category,
            .speaker = sanitized_speaker,
            .text = sanitized_text,
            .duration_s = safe_duration,
            .remaining_s = safe_duration,
            .priority = priority,
            .word_reveal_s = std::move(word_reveal_s),
        });
        return assigned_id;
    }

    std::size_t m_max_active = kDefaultMaxActiveSubtitles;
    std::uint64_t m_next_id = 0;
    std::vector<SubtitleCue> m_active;
};

struct ControlBindingIssue {
    std::string action;
    std::string conflict_action;
    std::string reason;
};

inline std::vector<ControlBindingIssue>
VerifyRebindableControls(const std::map<std::string, int>& bindings,
                         const std::vector<std::string>& required_actions) {
    std::vector<ControlBindingIssue> issues;
    for (const auto& action : required_actions) {
        const auto it = bindings.find(action);
        if (it == bindings.end()) {
            issues.push_back(ControlBindingIssue{
                .action = action,
                .conflict_action = {},
                .reason = "missing required binding",
            });
            continue;
        }
        if (it->second <= 0) {
            issues.push_back(ControlBindingIssue{
                .action = action,
                .conflict_action = {},
                .reason = "binding key code must be positive",
            });
        }
    }

    std::map<int, std::string> owner_by_key;
    for (const auto& [action, key_code] : bindings) {
        if (key_code <= 0) {
            continue;
        }
        const auto [it, inserted] = owner_by_key.emplace(key_code, action);
        if (!inserted) {
            issues.push_back(ControlBindingIssue{
                .action = action,
                .conflict_action = it->second,
                .reason = "duplicate key binding conflict",
            });
        }
    }
    return issues;
}

inline bool RebindAction(std::map<std::string, int>& bindings,
                         const std::string& action,
                         int new_key_code,
                         std::string& error) {
    if (action.empty()) {
        error = "action name must not be empty";
        return false;
    }
    if (new_key_code <= 0) {
        error = "key code must be positive";
        return false;
    }
    for (const auto& [existing_action, existing_key] : bindings) {
        if (existing_action != action && existing_key == new_key_code) {
            error = "key already bound to " + existing_action;
            return false;
        }
    }
    bindings[action] = new_key_code;
    error.clear();
    return true;
}

} // namespace Luminumbra::Client::UI
