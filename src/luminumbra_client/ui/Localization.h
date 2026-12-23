#pragma once

// Externalized UI localization catalog loader, fallback resolver, placeholder
// formatter, and deterministic pseudo-locale (qps-ploc) generator.
// Header-only and GL-free so both the client and unit tests share one contract.

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client::UI {

inline constexpr std::string_view kLocaleSchemaId = "luminumbra.locale.v1";
inline constexpr std::string_view kBaseLocaleTag = "en-US";
inline constexpr std::string_view kPseudoLocaleTag = "qps-ploc";
inline constexpr std::size_t kMaxLocaleFileBytes = 2u * 1024u * 1024u;
inline constexpr std::size_t kMaxLocaleStringBytes = 512u;
inline constexpr std::size_t kMaxLocaleKeyLength = 96u;
inline constexpr std::size_t kMaxLocaleTagLength = 35u;
inline constexpr std::size_t kMaxLocaleDisplayNameBytes = 64u;

inline bool IsAsciiLowerAlpha(char ch) {
    return ch >= 'a' && ch <= 'z';
}

inline bool IsAsciiDigit(char ch) {
    return ch >= '0' && ch <= '9';
}

inline bool IsAsciiAlphaNum(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || IsAsciiDigit(ch);
}

inline bool ValidateLocaleTag(std::string_view tag) {
    if (tag.size() < 2u || tag.size() > kMaxLocaleTagLength) {
        return false;
    }
    std::size_t pos = 0;
    std::size_t primary_len = 0;
    while (pos < tag.size() && IsAsciiLowerAlpha(tag[pos])) {
        ++primary_len;
        ++pos;
    }
    if (primary_len < 2u || primary_len > 3u) {
        return false;
    }
    while (pos < tag.size()) {
        if (tag[pos] != '-') {
            return false;
        }
        ++pos;
        std::size_t subtag_len = 0;
        while (pos < tag.size() && IsAsciiAlphaNum(tag[pos])) {
            ++subtag_len;
            ++pos;
        }
        if (subtag_len < 2u || subtag_len > 8u) {
            return false;
        }
    }
    return true;
}

inline bool ValidateLocaleKey(std::string_view key) {
    if (key.empty() || key.size() > kMaxLocaleKeyLength) {
        return false;
    }
    bool segment_start = true;
    for (const char ch : key) {
        if (segment_start) {
            if (!IsAsciiLowerAlpha(ch)) {
                return false;
            }
            segment_start = false;
            continue;
        }
        if (ch == '.') {
            segment_start = true;
            continue;
        }
        if (!IsAsciiLowerAlpha(ch) && !IsAsciiDigit(ch) && ch != '_') {
            return false;
        }
    }
    return !segment_start;
}

inline bool IsPlaceholderChar(char ch) {
    return IsAsciiLowerAlpha(ch) || IsAsciiDigit(ch) || ch == '_';
}

inline bool
ExtractPlaceholders(std::string_view text, std::vector<std::string>& out, std::string& error) {
    out.clear();
    std::set<std::string> seen;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '{') {
            if (i + 1u < text.size() && text[i + 1u] == '{') {
                ++i;
                continue;
            }
            const std::size_t close = text.find('}', i + 1u);
            if (close == std::string_view::npos) {
                error = "unclosed format placeholder";
                return false;
            }
            const std::string_view name = text.substr(i + 1u, close - (i + 1u));
            if (name.empty() || !IsAsciiLowerAlpha(name[0])) {
                error = "invalid format placeholder name";
                return false;
            }
            for (const char pc : name) {
                if (!IsPlaceholderChar(pc)) {
                    error = "invalid character in format placeholder";
                    return false;
                }
            }
            if (seen.insert(std::string(name)).second) {
                out.emplace_back(name);
            }
            i = close;
        } else if (ch == '}') {
            if (i + 1u < text.size() && text[i + 1u] == '}') {
                ++i;
                continue;
            }
            error = "unmatched closing brace in format string";
            return false;
        }
    }
    return true;
}

inline std::size_t Utf8CodepointCount(std::string_view text) {
    std::size_t count = 0;
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if ((byte & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

inline std::string_view PseudoMapAsciiChar(char ch) {
    switch (ch) {
        case 'a':
            return "\xC3\xA1"; // á
        case 'e':
            return "\xC3\xA9"; // é
        case 'i':
            return "\xC3\xAD"; // í
        case 'o':
            return "\xC3\xB3"; // ó
        case 'u':
            return "\xC3\xBA"; // ú
        case 'y':
            return "\xC3\xBD"; // ý
        case 'n':
            return "\xC3\xB1"; // ñ
        case 'c':
            return "\xC3\xA7"; // ç
        case 'A':
            return "\xC3\x81"; // Á
        case 'E':
            return "\xC3\x89"; // É
        case 'I':
            return "\xC3\x8D"; // Í
        case 'O':
            return "\xC3\x93"; // Ó
        case 'U':
            return "\xC3\x9A"; // Ú
        case 'Y':
            return "\xC3\x9D"; // Ý
        case 'N':
            return "\xC3\x91"; // Ñ
        case 'C':
            return "\xC3\x87"; // Ç
        default:
            return {};
    }
}

inline bool IsPseudoVowel(char ch) {
    return ch == 'a' || ch == 'e' || ch == 'i' || ch == 'o' || ch == 'u' || ch == 'A' ||
           ch == 'E' || ch == 'I' || ch == 'O' || ch == 'U';
}

// Deterministic pseudo-locale transform (qps-ploc):
// - Preserves {placeholder} tokens and escaped {{ / }} braces verbatim.
// - Replaces common ASCII letters with accented Latin-1 glyphs shipped in Lora.
// - Expands text length by ~35% (vowel elongation + bracket wrapper) to reveal truncation.
inline std::string GeneratePseudoLocale(std::string_view input) {
    std::string body;
    body.reserve(input.size() * 2u + 8u);
    std::size_t visible_chars = 0;

    for (std::size_t i = 0; i < input.size(); ++i) {
        const char ch = input[i];
        if (ch == '{') {
            if (i + 1u < input.size() && input[i + 1u] == '{') {
                body.append("{{");
                ++visible_chars;
                ++i;
                continue;
            }
            const std::size_t close = input.find('}', i + 1u);
            if (close != std::string_view::npos) {
                body.append(input.substr(i, close - i + 1u));
                i = close;
                continue;
            }
        } else if (ch == '}' && i + 1u < input.size() && input[i + 1u] == '}') {
            body.append("}}");
            ++visible_chars;
            ++i;
            continue;
        }

        const std::string_view mapped = PseudoMapAsciiChar(ch);
        if (!mapped.empty()) {
            body.append(mapped);
            if (IsPseudoVowel(ch)) {
                body.append(mapped);
            }
        } else {
            body.push_back(ch);
        }
        ++visible_chars;
    }

    // Ensure deterministic ~35% character expansion (including wrapper brackets) for short labels.
    const std::size_t target_body_extra = (visible_chars * 35u + 99u) / 100u;
    std::size_t current_non_placeholder_chars = 0;
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '{') {
            if (i + 1u < body.size() && body[i + 1u] == '{') {
                ++current_non_placeholder_chars;
                ++i;
                continue;
            }
            const std::size_t close = body.find('}', i + 1u);
            if (close != std::string::npos) {
                i = close;
                continue;
            }
        }
        const auto byte = static_cast<unsigned char>(body[i]);
        if ((byte & 0xC0u) != 0x80u) {
            ++current_non_placeholder_chars;
        }
    }
    const std::size_t desired_total = visible_chars + target_body_extra;
    // Account for '[' and ']' wrapper characters (2 codepoints).
    const std::size_t desired_body = desired_total > 2u ? desired_total - 2u : 0u;
    std::size_t pad_needed = desired_body > current_non_placeholder_chars
                                 ? desired_body - current_non_placeholder_chars
                                 : 0u;
    std::size_t pad_index = 0;
    while (pad_needed > 0u) {
        if (pad_index % 2u == 0u) {
            body.push_back('~');
        } else {
            body.append("\xC3\xA9"); // é
        }
        ++pad_index;
        --pad_needed;
    }

    std::string result;
    result.reserve(body.size() + 2u);
    result.push_back('[');
    result.append(body);
    result.push_back(']');
    return result;
}

inline std::string
FormatLocalizedTemplate(std::string_view tmpl,
                        const std::vector<std::pair<std::string_view, std::string_view>>& args) {
    std::string out;
    out.reserve(tmpl.size() + 16u);
    for (std::size_t i = 0; i < tmpl.size(); ++i) {
        const char ch = tmpl[i];
        if (ch == '{') {
            if (i + 1u < tmpl.size() && tmpl[i + 1u] == '{') {
                out.push_back('{');
                ++i;
                continue;
            }
            const std::size_t close = tmpl.find('}', i + 1u);
            if (close == std::string_view::npos) {
                out.push_back(ch);
                continue;
            }
            const std::string_view name = tmpl.substr(i + 1u, close - (i + 1u));
            bool replaced = false;
            for (const auto& [arg_name, arg_value] : args) {
                if (arg_name == name) {
                    out.append(arg_value);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                out.append(tmpl.substr(i, close - i + 1u));
            }
            i = close;
        } else if (ch == '}' && i + 1u < tmpl.size() && tmpl[i + 1u] == '}') {
            out.push_back('}');
            ++i;
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

namespace detail {

class LocaleOrderSax final : public nlohmann::json_sax<nlohmann::json> {
public:
    std::string error;
    std::vector<std::string> string_keys;

    bool null() override {
        return true;
    }
    bool boolean(bool) override {
        return true;
    }
    bool number_integer(number_integer_t) override {
        return true;
    }
    bool number_unsigned(number_unsigned_t) override {
        return true;
    }
    bool number_float(number_float_t, const string_t&) override {
        return true;
    }
    bool string(string_t&) override {
        return true;
    }
    bool binary(binary_t&) override {
        return true;
    }
    bool start_object(std::size_t) override {
        ++m_depth;
        if (m_depth == 1) {
            m_seen_top_keys.clear();
        } else if (m_depth == 2 && m_current_top_key == "strings") {
            m_in_strings = true;
            m_seen_string_keys.clear();
        }
        return true;
    }
    bool end_object() override {
        if (m_depth == 2 && m_in_strings) {
            m_in_strings = false;
        }
        --m_depth;
        return true;
    }
    bool start_array(std::size_t) override {
        ++m_depth;
        return true;
    }
    bool end_array() override {
        --m_depth;
        return true;
    }
    bool key(string_t& val) override {
        if (m_depth == 1) {
            if (!m_seen_top_keys.insert(val).second) {
                error = "duplicate top-level key: " + val;
                return false;
            }
            m_current_top_key = val;
        } else if (m_depth == 2 && m_in_strings) {
            if (!m_seen_string_keys.insert(val).second) {
                error = "duplicate locale string key: " + val;
                return false;
            }
            if (!string_keys.empty() && val < string_keys.back()) {
                error = "locale string keys must be strictly sorted: " + val;
                return false;
            }
            string_keys.push_back(val);
        }
        return true;
    }
    bool
    parse_error(std::size_t, const std::string&, const nlohmann::detail::exception& ex) override {
        if (error.empty()) {
            error = ex.what();
        }
        return false;
    }

private:
    int m_depth = 0;
    bool m_in_strings = false;
    std::string m_current_top_key;
    std::set<std::string> m_seen_top_keys;
    std::set<std::string> m_seen_string_keys;
};

} // namespace detail

struct LocaleCatalog {
    std::string locale;
    std::string display_name;
    std::string direction = "ltr";
    std::string fallback;
    std::map<std::string, std::string> strings;

    static bool
    LoadFromJsonString(std::string_view json_text, LocaleCatalog& out, std::string& error) {
        if (json_text.size() > kMaxLocaleFileBytes) {
            error = "locale catalog exceeds maximum size";
            return false;
        }

        detail::LocaleOrderSax sax;
        if (!nlohmann::json::sax_parse(json_text.begin(), json_text.end(), &sax)) {
            error = sax.error.empty() ? "invalid locale JSON" : sax.error;
            return false;
        }

        const auto doc = nlohmann::json::parse(json_text.begin(), json_text.end(), nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            error = "locale catalog root must be a JSON object";
            return false;
        }

        static const std::set<std::string> kAllowedTopKeys = {
            "schema", "locale", "display_name", "direction", "fallback", "strings"};
        for (const auto& [key, val] : doc.items()) {
            (void)val;
            if (kAllowedTopKeys.find(key) == kAllowedTopKeys.end()) {
                error = "unexpected top-level key in locale catalog: " + key;
                return false;
            }
        }

        if (!doc.contains("schema") || !doc["schema"].is_string() ||
            doc["schema"].get<std::string>() != std::string(kLocaleSchemaId)) {
            error = "locale catalog schema must equal luminumbra.locale.v1";
            return false;
        }

        if (!doc.contains("locale") || !doc["locale"].is_string()) {
            error = "locale tag missing or not a string";
            return false;
        }
        const std::string locale_tag = doc["locale"].get<std::string>();
        if (!ValidateLocaleTag(locale_tag)) {
            error = "invalid locale tag: " + locale_tag;
            return false;
        }

        if (!doc.contains("display_name") || !doc["display_name"].is_string()) {
            error = "display_name missing or not a string";
            return false;
        }
        const std::string display = doc["display_name"].get<std::string>();
        if (display.empty() || display.size() > kMaxLocaleDisplayNameBytes) {
            error = "display_name must be 1..64 bytes";
            return false;
        }

        if (!doc.contains("direction") || !doc["direction"].is_string()) {
            error = "direction missing or not a string";
            return false;
        }
        const std::string dir = doc["direction"].get<std::string>();
        if (dir != "ltr" && dir != "rtl") {
            error = "direction must be ltr or rtl";
            return false;
        }

        std::string fallback_tag;
        if (doc.contains("fallback") && !doc["fallback"].is_null()) {
            if (!doc["fallback"].is_string()) {
                error = "fallback must be a string or null";
                return false;
            }
            fallback_tag = doc["fallback"].get<std::string>();
            if (!ValidateLocaleTag(fallback_tag)) {
                error = "invalid fallback locale tag: " + fallback_tag;
                return false;
            }
        }

        if (!doc.contains("strings") || !doc["strings"].is_object() || doc["strings"].empty()) {
            error = "strings must be a non-empty JSON object";
            return false;
        }

        std::map<std::string, std::string> parsed_strings;
        for (const auto& [key, val] : doc["strings"].items()) {
            if (!ValidateLocaleKey(key)) {
                error = "invalid locale key: " + key;
                return false;
            }
            if (!val.is_string()) {
                error = "locale value must be a string for key: " + key;
                return false;
            }
            const std::string text = val.get<std::string>();
            if (text.empty() || text.size() > kMaxLocaleStringBytes) {
                error = "locale value must be 1..512 bytes for key: " + key;
                return false;
            }
            std::vector<std::string> placeholders;
            std::string ph_error;
            if (!ExtractPlaceholders(text, placeholders, ph_error)) {
                error = "key " + key + ": " + ph_error;
                return false;
            }
            parsed_strings.emplace(key, text);
        }

        out.locale = locale_tag;
        out.display_name = display;
        out.direction = dir;
        out.fallback = fallback_tag;
        out.strings = std::move(parsed_strings);
        error.clear();
        return true;
    }

    static bool
    LoadFromFile(const std::filesystem::path& path, LocaleCatalog& out, std::string& error) {
        std::error_code ec;
        const auto file_size = std::filesystem::file_size(path, ec);
        if (ec) {
            error = "cannot inspect locale file: " + path.string();
            return false;
        }
        if (file_size > kMaxLocaleFileBytes) {
            error = "locale file exceeds maximum size: " + path.string();
            return false;
        }
        std::ifstream input(path, std::ios::binary);
        if (!input.is_open()) {
            error = "cannot open locale file: " + path.string();
            return false;
        }
        std::string contents;
        contents.resize(static_cast<std::size_t>(file_size));
        if (file_size > 0u) {
            input.read(contents.data(), static_cast<std::streamsize>(file_size));
            if (!input) {
                error = "failed reading locale file: " + path.string();
                return false;
            }
        }
        return LoadFromJsonString(contents, out, error);
    }

    static LocaleCatalog MakePseudoLocale(const LocaleCatalog& source) {
        LocaleCatalog pseudo;
        pseudo.locale = std::string(kPseudoLocaleTag);
        pseudo.display_name = "Pseudo-Locale (Expansion)";
        pseudo.direction = source.direction;
        pseudo.fallback = source.locale;
        for (const auto& [key, value] : source.strings) {
            pseudo.strings.emplace(key, GeneratePseudoLocale(value));
        }
        return pseudo;
    }
};

class LocalizationCatalogSet {
public:
    void SetBase(LocaleCatalog base) {
        m_base = std::move(base);
    }

    void SetActive(LocaleCatalog active) {
        m_active = std::move(active);
    }

    void ClearActive() {
        m_active.reset();
    }

    void SetPseudoLocale(bool enabled) {
        m_pseudo_enabled = enabled;
        if (enabled) {
            m_pseudo = LocaleCatalog::MakePseudoLocale(m_base);
        }
    }

    const std::string& ActiveLocaleTag() const {
        if (m_pseudo_enabled) {
            return m_pseudo.locale;
        }
        if (m_active) {
            return m_active->locale;
        }
        return m_base.locale;
    }

    std::optional<std::string_view> ResolveExact(std::string_view key) const {
        if (m_pseudo_enabled) {
            if (const auto it = m_pseudo.strings.find(std::string(key));
                it != m_pseudo.strings.end()) {
                return it->second;
            }
        }
        if (m_active) {
            if (const auto it = m_active->strings.find(std::string(key));
                it != m_active->strings.end()) {
                return it->second;
            }
        }
        if (const auto it = m_base.strings.find(std::string(key)); it != m_base.strings.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::string_view Resolve(std::string_view key) const {
        const auto found = ResolveExact(key);
        if (!found) {
            return key;
        }
        return *found;
    }

    std::string
    Format(std::string_view key,
           const std::vector<std::pair<std::string_view, std::string_view>>& args) const {
        return FormatLocalizedTemplate(Resolve(key), args);
    }

    std::vector<std::string> MissingKeysInActive() const {
        std::vector<std::string> missing;
        if (!m_active) {
            return missing;
        }
        for (const auto& [key, val] : m_base.strings) {
            (void)val;
            if (m_active->strings.find(key) == m_active->strings.end()) {
                missing.push_back(key);
            }
        }
        return missing;
    }

    const LocaleCatalog& Base() const {
        return m_base;
    }

private:
    LocaleCatalog m_base;
    std::optional<LocaleCatalog> m_active;
    LocaleCatalog m_pseudo;
    bool m_pseudo_enabled = false;
};

} // namespace Luminumbra::Client::UI
