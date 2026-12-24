#pragma once

// Connects the play-together page to PlayTogether and the server browser. Constructing it is
// what switches the feature on: without it the main menu shows no entry and the page's buttons
// do nothing.

#include "PlayTogether.h"
#include "ui/PlayTogetherPage.h"
#include "ui/Rml_UIManager.h"

#include "luminumbra_common/persistence/AsyncSavedWorldCatalog.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Client {

// Set to 1 to show the entry points. They stay off until they are accepted for a release.
inline constexpr const char* kPlayTogetherSwitch = "LUMIN_PLAY_TOGETHER";
[[nodiscard]] bool PlayTogetherSwitchedOn();

// Pure, so that every wording can be tested without a window.
[[nodiscard]] UI::PlayTogetherView::Row DescribeServer(const Net::BrowserServer& server);
[[nodiscard]] std::vector<UI::PlayTogetherView::Row>
DescribeWorlds(const std::vector<Persistence::SavedWorld>& worlds, std::size_t capacity);

class PlayTogetherMenu {
public:
    static constexpr const char* kPage = "play_together.rml";

    // All three outlive the menu. `discovery` is what this game tells other games it runs.
    PlayTogetherMenu(PlayTogether& play,
                     Net::ServerBrowser& browser,
                     RmlUiManager& ui,
                     Net::DiscoveryIdentity discovery);
    ~PlayTogetherMenu();
    PlayTogetherMenu(const PlayTogetherMenu&) = delete;
    PlayTogetherMenu& operator=(const PlayTogetherMenu&) = delete;

    // Call once per frame after both PlayTogether::Poll and ServerBrowser::Poll.
    void Update();

private:
    [[nodiscard]] Rml::ElementDocument* Page() const;
    void Open();
    void Close();
    void JoinRow(const std::string& index);
    void HostRow(const std::string& index);
    void CopyRow(const std::string& index);
    void JoinAddress();
    void HostNew();
    [[nodiscard]] UI::PlayTogetherView View() const;

    PlayTogether& m_play;
    Net::ServerBrowser& m_browser;
    RmlUiManager& m_ui;
    Net::DiscoveryIdentity m_discovery;
    Persistence::AsyncSavedWorldCatalog m_catalog;
    std::vector<UI::PlayTogetherView::Row> m_hosted;
    std::string m_hosted_note;
    Persistence::AsyncSavedWorldCatalog m_own_catalog;
    std::vector<UI::PlayTogetherView::Row> m_own;
    std::string m_own_note;
    // What the page shows. A button names a row of this view, not of the list as it is now.
    std::optional<UI::PlayTogetherView> m_drawn;
    std::uint64_t m_drawn_document = 0;
    std::string m_direct;
    bool m_open = false;
    bool m_own_browser = false;
};

} // namespace Luminumbra::Client
