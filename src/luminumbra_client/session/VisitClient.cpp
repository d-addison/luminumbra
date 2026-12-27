#include "VisitClient.h"

#include "GuestBody.h"
#include "PlayTogetherMenu.h"
#include "VisitActions.h"

#include "core/FoliageDirectory.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_server/SessionScratch.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <utility>

namespace Luminumbra::Client {
namespace {
PlayTogetherConfig ControllerConfig(const VisitClientConfig& from) {
    PlayTogetherConfig config;
    config.world.root_path = from.root_path;
    config.world.packages_path = from.packages_path;
    config.world.species_directory = ResolveFoliageDirectory(from.root_path) / "species";
    config.directory = from.directory;
    config.own_directory = from.own_directory;
    config.port = Server::kSessionPort;
    config.any_port = true;
    return config;
}
} // namespace

struct VisitClient::State {
    State(const VisitClientConfig& config,
          Net::ServerBrowser& browser,
          RmlUiManager& ui,
          Net::DiscoveryIdentity discovery)
        : play(ControllerConfig(config))
        , menu(play, browser, ui, std::move(discovery)) {
        play.SetCharacter(config.character);
    }

    // The figure for the other players.
    Server::SessionScratch figures;
    PlayTogether play;
    PlayTogetherMenu menu;
    std::unique_ptr<GuestBody> body;
};

bool VisitClient::SwitchedOn() {
    return PlayTogetherSwitchedOn();
}
const char* VisitClient::Page() {
    return PlayTogetherMenu::kPage;
}

VisitClient::VisitClient(VisitClientConfig config,
                         Net::ServerBrowser& browser,
                         RmlUiManager& ui,
                         Net::DiscoveryIdentity discovery)
    : m_state(std::make_unique<State>(config, browser, ui, std::move(discovery))) {
    m_state->play.visit().before_release = std::move(config.before_release);
    if (std::string error; !others.Prepare(m_state->figures.path, error))
        LUMINUMBRA_CORE_WARN("Other players stay invisible: {}", error);
}
VisitClient::~VisitClient() = default;

VisitScreen VisitClient::Poll(bool menu_is_free) {
    auto& play = m_state->play;
    play.Poll();
    return NextVisitScreen(screen, play.stage(), play.visit().world() != nullptr, menu_is_free);
}

void VisitClient::Finish() {
    if (screen == VisitScreen::None && !m_state->play.Busy())
        m_state->play.visit().Clear();
    m_state->menu.Update();
}

void VisitClient::Leave() {
    m_state->play.Leave();
}
void VisitClient::Cancel() {
    m_state->play.Cancel();
}
void VisitClient::Shutdown() {
    m_state->play.Shutdown();
}

world::GameSession* VisitClient::world() const {
    auto* const runner = m_state->play.visit().world();
    return runner ? runner->Session() : nullptr;
}

std::string VisitClient::Character(std::uint64_t player) const {
    const auto* const runner = m_state->play.visit().world();
    return runner ? runner->SessionCharacter(player) : std::string{};
}

App::RemoteBody& VisitClient::TakeBody() {
    m_state->body = std::make_unique<GuestBody>(*m_state->play.visit().guest());
    return *m_state->body;
}
void VisitClient::DropBody() {
    m_state->body.reset();
}
App::RemoteBody* VisitClient::body() const {
    return m_state->body.get();
}

bool VisitClient::Act(world::SessionActionKind kind,
                      const Vec3& eye,
                      const Vec3& front,
                      std::string_view species) {
    auto* const guest = m_state->play.visit().guest();
    auto* const session = world();
    const auto* const terrain = session ? session->GetWorldSystem() : nullptr;
    if (!guest || !terrain)
        return false;
    const auto request = AimVisitAction(
        kind, *terrain, session->GetGroundObjects(), eye, front, species, guest->hands());
    return request && guest->Do(kind, request->aim, request->subject);
}

bool VisitClient::TendFire(std::uint32_t fire,
                           const Vec3& at,
                           world::HearthAction action,
                           std::uint8_t place) {
    auto* const guest = m_state->play.visit().guest();
    return guest && guest->Do(world::SessionActionKind::TendFire,
                              at,
                              fire | static_cast<std::uint32_t>(action) << 8 |
                                  static_cast<std::uint32_t>(place) << 16);
}

bool VisitClient::AskAt(world::SessionActionKind kind, const Vec3& at, std::uint32_t subject) {
    auto* const guest = m_state->play.visit().guest();
    return guest && guest->Do(kind, at, subject);
}

bool VisitClient::ChooseDeathCost(std::uint32_t cost, const Vec3& eye) {
    return AskAt(world::SessionActionKind::ChooseDeathCost, eye, cost);
}

bool VisitClient::Watch(bool watching, const Vec3& eye) {
    return AskAt(world::SessionActionKind::Watch, eye, watching ? 1 : 0);
}

bool VisitClient::ActAt(world::SessionActionKind kind, const Vec3& aim) {
    auto* const guest = m_state->play.visit().guest();
    if (!guest || !guest->Do(kind, aim))
        return false;
    // Answers can be lost with a link, so old aims make room.
    constexpr std::size_t kAims = 16;
    if (m_prop_aims.size() == kAims)
        m_prop_aims.pop_front();
    m_prop_aims.push_back(aim);
    return true;
}

world::LooseProps* VisitClient::props() const {
    auto* const session = world();
    return session ? session->Props() : nullptr;
}

std::uint64_t VisitClient::body_id() const {
    const auto* const guest = m_state->play.visit().guest();
    const auto* const entry = guest ? guest->body() : nullptr;
    return entry ? entry->ledger.state().key.id : 0;
}

std::optional<VisitClient::Answer> VisitClient::TakeAnswer() {
    auto* const guest = m_state->play.visit().guest();
    const auto answer = guest ? guest->TakeAnswer() : std::nullopt;
    const auto* const carried = hands();
    if (!answer || !carried)
        return std::nullopt;
    const auto ours = std::ranges::find_if(
        m_prop_aims, [&](const Vec3& aim) { return glm::distance(aim, answer->aim) < 0.01f; });
    const bool prop = ours != m_prop_aims.end();
    if (prop)
        m_prop_aims.erase(ours);
    // A prop in the hands speaks for itself. The other texts count ground items.
    return Answer{answer->kind,
                  answer->result,
                  answer->aim,
                  prop && answer->result == world::SessionActionResult::Done
                      ? std::string{}
                      : VisitActionText(answer->kind, answer->result, *carried),
                  prop};
}

std::vector<world::SessionDeed> VisitClient::TakeDeeds() {
    auto* const guest = m_state->play.visit().guest();
    auto* const session = world();
    if (!guest || !session)
        return {};
    auto deeds = guest->TakeDeeds();
    using Kind = world::SessionActionKind;
    for (const auto& deed : deeds)
        others.Gesture(World::SessionBodyKey(deed.player), deed.kind == Kind::Throw);
    return deeds;
}

std::optional<Vec3> VisitClient::HandsAt(const world::SessionDeed& deed) const {
    const auto* const session = world();
    const auto* const body =
        session ? session->BodyRoster().Find(World::SessionBodyKey(deed.player)) : nullptr;
    if (!body)
        return std::nullopt;
    const auto& at = body->ledger.state().position_mm;
    return glm::vec3(at[0], at[1] + 1200, at[2]) * 0.001f;
}

const world::SessionHands* VisitClient::hands() const {
    const auto* const guest = m_state->play.visit().guest();
    return guest ? guest->hands() : nullptr;
}

std::string VisitClient::Activity() const {
    return m_state->play.Activity();
}
std::optional<float> VisitClient::progress() const {
    return m_state->play.progress();
}

std::string VisitClient::LinkMessage(std::chrono::steady_clock::time_point now) {
    if (m_state->play.stage() != PlayStage::Reconnecting) {
        const bool back = std::exchange(m_link_lost, false);
        return back && m_state->play.stage() == PlayStage::Playing ? "Connected again"
                                                                   : std::string{};
    }
    if (m_link_lost && now < m_say_again)
        return {};
    m_link_lost = true;
    m_say_again = now + std::chrono::seconds(5);
    return Activity();
}

} // namespace Luminumbra::Client
