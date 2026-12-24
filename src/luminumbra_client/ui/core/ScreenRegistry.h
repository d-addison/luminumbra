#pragma once

#include "core/FilesystemPath.h"
#include "debug/DeveloperWidgetRegistry.h"
#include "ui/HudLayout.h"
#include "ui/core/ScreenRegistration.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra::Client::UI {

// RmlUi resolves sheets, templates and images relative to the document URL.
// Give each mount a distinct virtual prefix, including in RmlUi's caches.
// Physical roots come from the host alone. Capture policy still owns file reads.
class ScreenRegistry {
public:
    explicit ScreenRegistry(std::filesystem::path asset_root)
        : m_assetRoot(std::move(asset_root)) {}
    ScreenRegistry(const ScreenRegistry&) = delete;
    ScreenRegistry& operator=(const ScreenRegistry&) = delete;

    Debug::DeveloperWidgetRegistry& Widgets() {
        return m_widgets;
    }

    const Debug::DeveloperWidgetRegistry& Widgets() const {
        return m_widgets;
    }

    // Elements of the in-game display, declared by the game.
    HudElements& Hud() {
        return m_hud;
    }

    const HudElements& Hud() const {
        return m_hud;
    }

    bool RegisterMount(std::string name, std::filesystem::path root) {
        constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
        if (name.empty() || name.find_first_not_of(allowed) != std::string::npos || root.empty())
            return false;
        if (!Filesystem::IsAbsolutePath(root)) {
            if (root.has_root_path() || std::find(root.begin(), root.end(), "..") != root.end())
                return false;
            root = m_assetRoot / root;
        }
        return m_mounts.try_emplace(std::move(name), std::move(root)).second;
    }

    bool
    RegisterScreen(Debug::WidgetDef screen, const std::string& mount, const std::string& document) {
        if (!m_mounts.contains(mount) || !ValidPath(document) || !document.ends_with(".rml"))
            return false;
        screen.presentation = Debug::Presentation::Screen;
        screen.document_url = std::string(kPrefix) + mount + "/" + document;
        return m_widgets.Register(std::move(screen));
    }

    bool RegisterScreen(const LumUiScreenDesc& desc) {
        if (desc.struct_size < sizeof(LumUiScreenDesc) || desc.element_count > 1024 ||
            (desc.element_count && !desc.elements))
            return false;
        Debug::WidgetDef screen;
        std::string mount, document;
        if (!Copy(desc.id, screen.id) || !Copy(desc.mount, mount) ||
            !Copy(desc.document, document) || !Copy(desc.title, screen.title) ||
            !Copy(desc.first_focus, screen.first_focus) || !Copy(desc.back, screen.back))
            return false;
        for (std::uint32_t i = 0; i < desc.element_count; ++i) {
            std::string element;
            if (!Copy(desc.elements[i], element) || element.empty() ||
                std::find(screen.elements.begin(), screen.elements.end(), element) !=
                    screen.elements.end())
                return false;
            screen.elements.push_back(std::move(element));
        }
        return RegisterScreen(std::move(screen), mount, document);
    }

    LumUiScreenRegistrar Registrar() {
        return {sizeof(LumUiScreenRegistrar), this, &RegisterFromHost};
    }

    std::string DocumentPath(const std::string& id) const {
        const auto* screen = m_widgets.Find(id);
        if (!screen || screen->presentation != Debug::Presentation::Screen)
            return {};
        if (!screen->document_url.empty())
            return screen->document_url;
        // Older native widget registrations use the relative filename as their id.
        return ValidPath(id) && id.ends_with(".rml") ? "data/ui/" + id : std::string{};
    }

    std::filesystem::path ResolveFile(std::string_view path) const {
        if (!ValidPath(path))
            return {};
        const auto* root = &m_assetRoot;
        if (path.starts_with(kPrefix)) {
            path.remove_prefix(kPrefix.size());
            const auto slash = path.find('/');
            const auto it = m_mounts.find(path.substr(0, slash));
            if (slash == std::string_view::npos || it == m_mounts.end())
                return {};
            root = &it->second;
            path.remove_prefix(slash + 1);
        }
        try {
            return *root / Filesystem::PathFromUtf8(path);
        } catch (const std::filesystem::filesystem_error&) {
            return {};
        }
    }

    void Shutdown() {
        m_widgets.Shutdown();
        m_hud.Clear();
        m_mounts.clear();
    }

private:
    static constexpr std::string_view kPrefix = "ui-mounts/";

    static bool ValidPath(std::string_view path) {
        if (path.empty() ||
            std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32; }) ||
            path.find_first_of("\\:?#") != std::string_view::npos)
            return false;
        for (;;) {
            const auto end = path.find('/');
            const auto part = path.substr(0, end);
            if (part.empty() || part == "." || part == "..")
                return false;
            if (end == std::string_view::npos)
                return true;
            path.remove_prefix(end + 1);
        }
    }

    static bool Copy(LumStrView view, std::string& out) {
        if (view.len > 4096 || (view.len && !view.data))
            return false;
        if (view.len)
            out.assign(view.data, static_cast<std::size_t>(view.len));
        return out.find('\0') == std::string::npos;
    }

    static LumStatus LUM_CALL RegisterFromHost(void* host, const LumUiScreenDesc* screen) noexcept {
        try {
            return host && screen && static_cast<ScreenRegistry*>(host)->RegisterScreen(*screen)
                       ? LUM_STATUS_OK
                       : LUM_STATUS_ERROR;
        } catch (...) {
            return LUM_STATUS_ERROR;
        }
    }

    std::filesystem::path m_assetRoot;
    std::map<std::string, std::filesystem::path, std::less<>> m_mounts;
    HudElements m_hud;
    Debug::DeveloperBindings m_bindings;
    Debug::DeveloperWidgetRegistry m_widgets{m_bindings};
};

} // namespace Luminumbra::Client::UI
