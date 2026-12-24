#include "PlayTogetherMenu.h"

#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/net/SessionJoinProtocol.h"
#include "ui/GameUiActions.h"

#include <RmlUi/Core/ElementDocument.h>

#include <charconv>
#include <utility>

namespace Luminumbra::Client {
namespace {
using Row = UI::PlayTogetherView::Row;

constexpr const char* kActions[] = {"together.join",
                                    "together.join_address",
                                    "together.as_new",
                                    "together.host",
                                    "together.host_saved",
                                    "together.refresh",
                                    "together.cancel"};

const Row* PickRow(const std::vector<Row>& rows, const std::string& index) {
    std::size_t at = rows.size();
    const auto [end, error] = std::from_chars(index.data(), index.data() + index.size(), at);
    if (error != std::errc{} || end != index.data() + index.size() || at >= rows.size())
        return nullptr;
    return rows[at].enabled ? &rows[at] : nullptr;
}

} // namespace

bool PlayTogetherSwitchedOn() {
    const auto value = Core::ReadEnvironment(kPlayTogetherSwitch);
    return value && *value == "1";
}

Row DescribeServer(const Net::BrowserServer& row) {
    Row out;
    out.id = row.server.endpoint;
    if (row.server.max_players == 0) {
        out.name = row.server.endpoint;
        out.detail = row.presence == Net::ServerPresence::Unreachable ? "No answer" : "Asking";
        return out;
    }
    out.name = row.server.world.empty() ? row.server.name : row.server.world;
    out.detail = std::to_string(row.server.players) + " of " +
                 std::to_string(row.server.max_players) + " players";
    if (row.ping_ms)
        out.detail += ", " + std::to_string(*row.ping_ms) + " ms";
    // Only another version is certain to be refused. A full world still takes back its own
    // players, and the host names anything else that differs.
    if (row.server.identity.protocol_version != Net::kSessionDiscoveryProtocol) {
        out.detail = "Other game version";
        return out;
    }
    if (row.full)
        out.detail += ", full";
    if (row.presence == Net::ServerPresence::Unreachable)
        out.detail += ", no answer";
    out.enabled = true;
    return out;
}

PlayTogetherMenu::PlayTogetherMenu(PlayTogether& play,
                                   Net::ServerBrowser& browser,
                                   RmlUiManager& ui,
                                   Net::DiscoveryIdentity discovery)
    : m_play(play)
    , m_browser(browser)
    , m_ui(ui)
    , m_discovery(std::move(discovery)) {
    m_discovery.protocol_version = Net::kSessionDiscoveryProtocol;
    const auto on = [&](const char* name, UI::ButtonCallback callback) {
        (void)m_ui.Actions().Set(UI::ActionKey<UI::ButtonCallback>{name}, std::move(callback));
    };
    on("together.join", [this](const UI::ButtonEvent& event) { JoinRow(event.value); });
    on("together.join_address", [this](const UI::ButtonEvent&) { JoinAddress(); });
    on("together.as_new", [this](const UI::ButtonEvent&) { (void)m_play.JoinAsNewPlayer(); });
    on("together.host", [this](const UI::ButtonEvent&) { HostNew(); });
    on("together.host_saved", [this](const UI::ButtonEvent& event) { HostRow(event.value); });
    on("together.refresh", [this](const UI::ButtonEvent&) {
        if (m_play.Busy())
            return;
        Close();
        Open();
    });
    on("together.cancel", [this](const UI::ButtonEvent&) { m_play.Cancel(); });
}

PlayTogetherMenu::~PlayTogetherMenu() {
    Close();
    for (const char* name : kActions)
        (void)m_ui.Actions().Remove(UI::ActionKey<UI::ButtonCallback>{name});
}

Rml::ElementDocument* PlayTogetherMenu::Page() const {
    auto* status = m_ui.HostedElement("together_status");
    return status ? status->GetOwnerDocument() : nullptr;
}

void PlayTogetherMenu::Open() {
    m_open = true;
    if (!m_browser.Running()) {
        Net::ServerBrowserConfig config;
        config.local = m_discovery;
        m_own_browser = m_browser.Start(std::move(config));
    }
    m_browser.Refresh();
    m_hosted.clear();
    m_hosted_note = "Looking for your worlds";
    // The scan runs on another thread, so it gets copies.
    m_catalog.Request([worlds = m_play.WorldsDirectory(),
                       runtime = m_play.RuntimeDirectory()](const std::stop_token& stop) {
        return Persistence::EnumerateSavedWorlds(worlds, runtime, stop);
    });
}

void PlayTogetherMenu::Close() {
    if (!m_open)
        return;
    m_open = false;
    m_drawn.reset();
    m_catalog.Cancel();
    m_direct.clear();
    // The game may have started the browser for another screen.
    if (std::exchange(m_own_browser, false))
        m_browser.Stop();
}

void PlayTogetherMenu::JoinRow(const std::string& index) {
    const Row* row = m_drawn ? PickRow(m_drawn->servers, index) : nullptr;
    if (!row)
        return;
    for (const auto& server : m_browser.Servers()) {
        if (server.server.endpoint == row->id) {
            const auto found = server;
            (void)m_play.Join(found);
            return;
        }
    }
}

void PlayTogetherMenu::HostRow(const std::string& index) {
    if (const Row* row = m_drawn ? PickRow(m_drawn->hosted, index) : nullptr)
        (void)m_play.HostSaved(row->id);
}

void PlayTogetherMenu::JoinAddress() {
    auto* page = Page();
    if (!page || m_play.Busy())
        return;
    const auto address = UI::ReadPlayTogetherField(*page, "together_address");
    if (!m_play.JoinAddress(address, [this]() -> const std::vector<Net::BrowserServer>& {
            return m_browser.Servers();
        }))
        return;
    if (!m_direct.empty() && m_direct != address)
        m_browser.RemoveDirect(m_direct);
    m_direct = address;
    (void)m_browser.AddDirect(address);
}

void PlayTogetherMenu::HostNew() {
    if (auto* page = Page())
        (void)m_play.HostNew(UI::ReadPlayTogetherField(*page, "together_name"),
                             UI::ReadPlayTogetherField(*page, "together_seed"),
                             UI::ReadPlayTogetherField(*page, "together_preset"));
}

UI::PlayTogetherView PlayTogetherMenu::View() const {
    UI::PlayTogetherView view;
    view.activity = m_play.Activity();
    view.notice = m_play.notice();
    view.progress = m_play.progress();
    view.busy = m_play.Busy();
    view.can_join_as_new = m_play.CanJoinAsNewPlayer();
    for (const auto& server : m_browser.Servers()) {
        if (view.servers.size() == UI::kTogetherServerRows)
            break;
        view.servers.push_back(DescribeServer(server));
    }
    if (!m_browser.Running())
        view.servers_note = "This computer could not open a network connection.";
    else if (!m_browser.LanAvailable())
        view.servers_note = "Another program uses the discovery port. Type the address instead.";
    else if (view.servers.empty())
        view.servers_note = "Looking for worlds on your local network";
    view.hosted = m_hosted;
    view.hosted_note = m_hosted_note;
    return view;
}

void PlayTogetherMenu::Update() {
    if (auto* entry = m_ui.HostedElement("play_together_btn"))
        entry->SetClass("hidden", false);

    auto* page = Page();
    if (!page) {
        const auto stage = m_play.stage();
        // Nobody can see a join that has not reached a world yet, so leaving the page ends it.
        if (m_open && (stage == PlayStage::StartingHost || stage == PlayStage::Asking ||
                       stage == PlayStage::Joining))
            m_play.Cancel();
        Close();
        return;
    }
    if (!m_open)
        Open();
    if (auto scanned = m_catalog.Poll()) {
        m_hosted.clear();
        for (const auto& world : scanned->worlds) {
            if (m_hosted.size() == UI::kTogetherHostedRows)
                break;
            const bool good = world.error.empty();
            m_hosted.push_back(
                {world.metadata.worldId,
                 world.metadata.name.empty() ? world.metadata.worldId : world.metadata.name,
                 good ? std::string{} : world.error,
                 good});
        }
        m_hosted_note = scanned->error;
        if (scanned->worlds.size() > UI::kTogetherHostedRows)
            m_hosted_note = "Only some of your hosted worlds are shown.";
    }
    auto view = View();
    if (m_drawn && m_drawn_document == m_ui.document_generation() && *m_drawn == view)
        return;
    UI::DrawPlayTogether(*page, view);
    m_drawn = std::move(view);
    m_drawn_document = m_ui.document_generation();
}

} // namespace Luminumbra::Client
