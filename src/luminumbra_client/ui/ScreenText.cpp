#include "ui/ScreenText.h"

#include "core/Log.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementText.h>

namespace Luminumbra::Client::UI {

void ScreenText::Remember(const std::map<std::string, std::string>& strings) {
    for (const auto& [key, text] : strings)
        m_keys.try_emplace(text, key);
}

void ScreenText::SetLanguage(const std::filesystem::path& folder, const std::string& tag) {
    std::string error;
    LocaleCatalog catalog;
    if (m_catalogs.Base().strings.empty()) {
        if (!LocaleCatalog::LoadFromFile(
                folder / (std::string(kBaseLocaleTag) + ".json"), catalog, error)) {
            LUMINUMBRA_CORE_WARN("Screen text: {}", error);
            return;
        }
        Remember(catalog.strings);
        m_catalogs.SetBase(std::move(catalog));
    }
    m_catalogs.ClearActive();
    m_catalogs.SetPseudoLocale(tag == kPseudoLocaleTag);
    if (tag == kPseudoLocaleTag) {
        Remember(LocaleCatalog::MakePseudoLocale(m_catalogs.Base()).strings);
        return;
    }
    if (tag == kBaseLocaleTag || !ValidateLocaleTag(tag))
        return;
    LocaleCatalog other;
    if (!LocaleCatalog::LoadFromFile(folder / (tag + ".json"), other, error)) {
        LUMINUMBRA_CORE_WARN("Screen text '{}': {}", tag, error);
        return;
    }
    Remember(other.strings);
    m_catalogs.SetActive(std::move(other));
}

std::optional<std::string> ScreenText::Translate(std::string_view shown) const {
    const auto key = m_keys.find(shown);
    if (key == m_keys.end())
        return std::nullopt;
    const auto text = m_catalogs.ResolveExact(key->second);
    return text ? std::optional<std::string>(*text) : std::nullopt;
}

void ScreenText::Apply(Rml::Element& root) const {
    if (auto* text = rmlui_dynamic_cast<Rml::ElementText*>(&root)) {
        const std::string whole = text->GetText();
        const auto first = whole.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return;
        const auto last = whole.find_last_not_of(" \t\r\n");
        const auto shown = std::string_view(whole).substr(first, last - first + 1);
        if (const auto next = Translate(shown); next && *next != shown)
            text->SetText(whole.substr(0, first) + *next + whole.substr(last + 1));
        return;
    }
    for (int i = 0; i < root.GetNumChildren(); ++i)
        Apply(*root.GetChild(i));
}

} // namespace Luminumbra::Client::UI
