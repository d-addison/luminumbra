#include "app/ContainerUse.h"

#include "app/PropUse.h"
#include "audio/WorldSounds.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ItemContainers.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/PlayerAvatar.h"
#include "luminumbra_common/world/SessionAction.h"
#include "session/VisitClient.h"
#include "ui/Rml_UIManager.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Containers::LidState;
using world::ContainerAct;
using world::ContainerRequest;

static_assert(UI::ContainerView::kMaxRows == luminumbra::game::ItemContainers::kMaxSlots);
constexpr double kLidSeconds = 3.0; // an answer that takes longer is lost

std::string Label(std::string text) {
    std::ranges::replace(text, '-', ' ');
    std::ranges::replace(text, '_', ' ');
    if (!text.empty() && text.front() >= 'a' && text.front() <= 'z')
        text.front() = static_cast<char>(text.front() - 'a' + 'A');
    return text;
}

std::string Kilograms(std::uint64_t grams) {
    char text[32];
    static_cast<void>(
        std::snprintf(text, sizeof(text), "%.1f", static_cast<double>(grams) / 1000.0));
    return text;
}

world::SessionActionKind KindOf(ContainerAct act) {
    using Kind = world::SessionActionKind;
    switch (act) {
        case ContainerAct::Open:
            return Kind::OpenContainer;
        case ContainerAct::Close:
            return Kind::CloseContainer;
        case ContainerAct::Take:
            return Kind::TakeOut;
        case ContainerAct::TakeToPack:
            return Kind::TakeToPack;
        case ContainerAct::PutFromPack:
            return Kind::PutFromPack;
        case ContainerAct::TakeAll:
            return Kind::TakeAll;
        case ContainerAct::Store:
            break;
    }
    return Kind::PutIn;
}

} // namespace

std::string ItemLabel(std::string_view container_id) {
    return Label(std::string(container_id));
}

std::string ContainerLabel(std::string_view definition) {
    const auto last = definition.find_last_of("_-");
    return Label(
        std::string(last == std::string_view::npos ? definition : definition.substr(last + 1)));
}

const world::PlacedContainer*
ContainerInSight(const ContainerHands& hands, const glm::dvec3& eye, const glm::dvec3& front) {
    const auto* all = hands.session.PlacedContainers();
    const auto* closest =
        all && hands.body ? all->Within(World::SessionBodyKey(hands.body)) : nullptr;
    if (!closest)
        return nullptr;
    const auto to = glm::dvec3(closest->Position()) - eye;
    const double away = std::hypot(to.x, to.z);
    const double ahead = std::hypot(front.x, front.z);
    // Close to it, or looking straight down, there is no direction to compare.
    if (away < 0.6 || ahead < 0.1)
        return closest;
    return (to.x * front.x + to.z * front.z) / (away * ahead) > 0.5 ? closest : nullptr;
}

std::string ContainerPrompt(const world::PlacedContainer& container,
                            const world::WorldContainers& all,
                            std::string_view key) {
    const auto* state = all.StateOf(container);
    if (!state || key.empty())
        return {};
    std::string name = ContainerLabel(state->definition_id);
    std::ranges::transform(name, name.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return "<div><strong>" + Rml::StringUtilities::EncodeRml(std::string(key)) + "</strong> Open " +
           Rml::StringUtilities::EncodeRml(name) + "</div>";
}

std::optional<UI::ContainerView> DescribeContainer(const ContainerHands& hands, std::uint32_t id) {
    const auto* all = hands.session.PlacedContainers();
    const auto* items = hands.session.Items();
    const auto* placed = all && hands.body ? all->Find(id) : nullptr;
    const auto* state = placed ? all->StateOf(*placed) : nullptr;
    if (!state || !items || !items->Containers())
        return std::nullopt;
    const auto key = World::SessionBodyKey(hands.body);
    const auto choices = all->Choices(key, *placed);
    if (std::ranges::all_of(choices, [](const auto& choice) {
            return choice.why_not == Containers::Refusal::OutOfReach;
        }))
        return std::nullopt;

    UI::ContainerView view;
    view.title = ContainerLabel(state->definition_id);
    const auto* held = hands.session.HeldItemOf(key);
    const bool open = state->lid == LidState::Open;
    for (const auto& stack : state->store.slots) {
        UI::ContainerView::Row row;
        if (!stack.empty())
            row = {.name = ItemLabel(stack.item_id),
                   .count = stack.count,
                   .item = world::ContainerItemTag(stack.item_id),
                   .can_take = open && !held};
        view.rows.push_back(std::move(row));
    }
    view.load =
        Kilograms(Containers::StoreMassG(state->store, items->Containers()->tables->items)) +
        " of " + Kilograms(state->store.max_mass_g) + " kg";
    const auto* item = held ? items->FindByType(held->type) : nullptr;
    view.held = !held ? "Your hand is empty."
                      : "In your hand: " + (item ? ItemLabel(item->container_id) : "Something");
    const auto put =
        std::ranges::find(choices, Containers::Verb::Put, &Containers::ContextAction::verb);
    view.can_store = held && put != choices.end() && put->enabled();
    if (!open)
        view.notice = state->lid == LidState::Closing ? "It is closing." : "Opening...";
    else if (held && !view.can_store)
        view.notice = "What you hold does not fit in here.";
    else if (held)
        view.notice = "Store or drop what you hold to take something else.";
    return view;
}

std::vector<Audio::WorldSound> ContainerSounds(std::span<const Containers::ContainerEvent> events,
                                               const world::WorldContainers& all,
                                               const luminumbra::game::ItemCatalogue* items) {
    std::vector<Audio::WorldSound> out;
    for (const auto& event : events) {
        const bool lid = event.kind == Containers::EventKind::OpenStarted ||
                         event.kind == Containers::EventKind::CloseStarted;
        // Into the hand is heard as the hand's; into a pack as the item's.
        const bool moved = event.kind == Containers::EventKind::ItemPut ||
                           (event.kind == Containers::EventKind::ItemTaken &&
                            event.verb == Containers::Verb::Transfer);
        if (!lid && !moved)
            continue;
        const auto placed =
            std::ranges::find(all.All(), event.container_id, &world::PlacedContainer::identity);
        if (placed == all.All().end())
            continue;
        std::string material;
        if (lid) {
            if (const auto* body = all.BodyOf(*placed))
                material = body->sound;
        } else if (const auto* item = items ? items->FindByContainerId(event.item_id) : nullptr) {
            material = item->sound;
        }
        Audio::WorldSound sound;
        sound.state.position = placed->Position();
        if (material.empty()) {
            if (lid)
                continue; // no sound was chosen for it
            sound.event = "item_put_down";
        } else {
            sound.material = std::move(material);
            sound.contact = Audio::SurfaceContact::Impact;
        }
        out.push_back(std::move(sound));
    }
    return out;
}

ContainerHands
LocalContainerHands(world::GameSession& session, VisitClient* visit, RmlUiManager* ui) {
    if (visit)
        return {.session = session,
                .body = visit->body_id(),
                .send = [&session, visit](const ContainerRequest& request) {
                    const auto* all = session.PlacedContainers();
                    if (const auto* placed = all ? all->Find(request.id) : nullptr)
                        (void)visit->AskAt(KindOf(request.act),
                                           Vec3(placed->Position()),
                                           world::ContainerSubject(request));
                }};
    return {.session = session,
            .body = LoneAvatar(session),
            .send = [&session, ui](const ContainerRequest& request) {
                const auto result = session.SubmitCommand(
                    world::ContainerCommand(request),
                    {Commands::EntryPoint::Shortcut, Commands::Authority::Authoritative});
                if (ui && !result.message.empty() && result.status != Commands::Status::Queued &&
                    result.status != Commands::Status::Ok)
                    ui->ShowMessage(result.message);
            }};
}

void ContainerScreen::Bind(RmlUiManager& ui) {
    const auto on = [&](const char* name, auto act) {
        static_cast<void>(ui.Actions().Set(UI::ActionKey<UI::ButtonCallback>{name}, act));
    };
    on("container.take", [this](const UI::ButtonEvent& event) {
        std::uint32_t slot = 0;
        const auto* end = event.value.data() + event.value.size();
        if (const auto read = std::from_chars(event.value.data(), end, slot);
            read.ec == std::errc{} && read.ptr == end)
            Click(ContainerAct::Take, slot);
    });
    on("container.store", [this](const UI::ButtonEvent&) { Click(ContainerAct::Store); });
    on("container.close", [this](const UI::ButtonEvent&) { Click(ContainerAct::Close); });
}

void ContainerScreen::Click(ContainerAct act, std::uint32_t slot) {
    // The item that the player saw, so that a click never takes what lies there by now.
    const auto item = slot < m_view.rows.size() ? m_view.rows[slot].item : 0u;
    if (m_id != 0)
        m_clicks.push_back({act, slot, act == ContainerAct::Take ? item : 0u});
}

void ContainerScreen::Open(const ContainerHands& hands, std::uint32_t id, double now) {
    *this = {};
    m_id = id;
    m_since = now;
    hands.send({ContainerAct::Open, id});
}

bool ContainerScreen::Update(const ContainerHands& hands, RmlUiManager* ui, double now) {
    const auto view = DescribeContainer(hands, m_id);
    if (!view)
        return false;
    const auto* all = hands.session.PlacedContainers();
    const auto lid = all->StateOf(*all->Find(m_id))->lid;
    const bool shut = lid == LidState::Closed || lid == LidState::Closing;
    if (shut && (m_seen_open || now - m_since > kLidSeconds))
        return false;
    m_seen_open = m_seen_open || !shut;
    for (const auto& click : std::exchange(m_clicks, {})) {
        if (click.act == ContainerAct::Close)
            return false;
        hands.send({click.act, m_id, click.slot, click.item});
    }
    // The page can load some frames after it was asked for.
    auto* rows = ui ? ui->HostedElement("container_slots") : nullptr;
    if (auto* page = rows ? rows->GetOwnerDocument() : nullptr;
        page && (*view != m_view || !rows->HasAttribute("data-drawn"))) {
        UI::DrawContainer(*page, *view);
        rows->SetAttribute("data-drawn", "");
    }
    m_view = *view;
    return true;
}

void ContainerScreen::Leave(const ContainerHands& hands) {
    if (m_id != 0 && DescribeContainer(hands, m_id))
        hands.send({ContainerAct::Close, m_id});
    *this = {};
}

void ContainerScreen::PutAway(const ContainerHands& hands, double now) {
    const auto* all = hands.session.PlacedContainers();
    const auto key = World::SessionBodyKey(hands.body);
    const auto* closest = all && hands.body ? all->Within(key) : nullptr;
    if (!closest || !hands.session.HeldItemOf(key))
        return;
    m_put_away = closest->id;
    m_put_away_since = now;
    if (all->StateOf(*closest)->lid != LidState::Open)
        hands.send({ContainerAct::Open, closest->id});
}

void ContainerScreen::Continue(const ContainerHands& hands, double now) {
    if (m_put_away == 0)
        return;
    const auto view = DescribeContainer(hands, m_put_away);
    if (!view || now - m_put_away_since > kLidSeconds) {
        m_put_away = 0;
        return;
    }
    const auto* all = hands.session.PlacedContainers();
    if (all->StateOf(*all->Find(m_put_away))->lid != LidState::Open)
        return;
    // The world says why when it does not fit.
    hands.send({ContainerAct::Store, m_put_away});
    m_put_away = 0;
}

} // namespace Luminumbra::Client::App
