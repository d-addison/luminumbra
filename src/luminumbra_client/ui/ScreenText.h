#pragma once

// The language of the authored screens. Screen files carry the English text; a catalog in
// data/locales gives each text a stable key and its translation. Text that no catalog names
// (player data, numbers) is left alone.

#include "ui/Localization.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Rml {
class Element;
}

namespace Luminumbra::Client::UI {

struct Language {
    std::string tag;
    std::string name; // in its own language
};

// English first, then every other valid catalog in `folder` by tag. A broken file is skipped.
[[nodiscard]] inline std::vector<Language> FindLanguages(const std::filesystem::path& folder) {
    std::vector<Language> found;
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end;
         it.increment(error)) {
        LocaleCatalog catalog;
        std::string reason;
        if (it->path().extension() == ".json" &&
            LocaleCatalog::LoadFromFile(it->path(), catalog, reason) &&
            catalog.locale != kPseudoLocaleTag)
            found.push_back({catalog.locale, catalog.display_name});
    }
    std::sort(found.begin(), found.end(), [](const Language& a, const Language& b) {
        const bool a_base = a.tag == kBaseLocaleTag;
        const bool b_base = b.tag == kBaseLocaleTag;
        return a_base != b_base ? a_base : a.tag < b.tag;
    });
    return found;
}

class ScreenText {
public:
    // Reads the catalogs in `folder`. An unknown tag shows English. The pseudo-locale is
    // accepted for tests and is never listed.
    void SetLanguage(const std::filesystem::path& folder, const std::string& tag);
    // The text to show instead of `shown`, which may be English or any language used since
    // the first call. Nothing when no catalog names it.
    [[nodiscard]] std::optional<std::string> Translate(std::string_view shown) const;
    // Replaces every authored text below `root`.
    void Apply(Rml::Element& root) const;

private:
    void Remember(const std::map<std::string, std::string>& strings);

    LocalizationCatalogSet m_catalogs;
    std::map<std::string, std::string, std::less<>> m_keys; // shown text -> key
};

} // namespace Luminumbra::Client::UI
