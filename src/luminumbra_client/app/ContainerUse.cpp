#include "app/ContainerUse.h"

#include "app/PropUse.h"
#include "audio/BodyActionSounds.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ItemContainers.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/LooseProps.h"
#include "luminumbra_common/world/PlayerAvatar.h"
#include "luminumbra_common/world/SessionAction.h"
#include "session/VisitClient.h"
#include "ui/Rml_UIManager.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Containers::LidState;
using UI::ItemSide;
using UI::ItemSpot;
using world::ContainerAct;
using world::ContainerRequest;
using world::PackAct;
using world::PackRequest;

static_assert(UI::ContainerView::kMaxRows == luminumbra::game::ItemContainers::kMaxSlots);
static_assert(UI::ContainerView::kPackPlaces == world::BodyPacks::kPlaces);
constexpr double kLidSeconds = 3.0; // an answer that takes longer is lost
constexpr double kLitSeconds = 0.9; // how long a place shows that something arrived
// A little longer than one action keeps a player's hands busy on the host.
constexpr double kVisitPause = 0.25;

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

world::SessionActionKind KindOf(PackAct act) {
    using Kind = world::SessionActionKind;
    switch (act) {
        case PackAct::Stow:
            return Kind::StowInPack;
        case PackAct::Hold:
            return Kind::HoldFromPack;
        case PackAct::Eat:
            return Kind::EatFromPack;
        case PackAct::Make:
            return Kind::MakeItem;
        case PackAct::Repair:
            return Kind::RepairItem;
        case PackAct::Arrange:
            break;
    }
    return Kind::ArrangePack;
}

// Its rendered picture, or a drawn shape while the item has no model.
UI::ContainerView::Row DescribeItem(const luminumbra::game::ItemCatalogue& items,
                                    const Containers::ItemStack& stack) {
    if (stack.empty())
        return {};
    UI::ContainerView::Row row{.name = ItemLabel(stack.item_id),
                               .count = stack.count,
                               .item = world::ContainerItemTag(stack.item_id)};
    const auto* item = items.FindByContainerId(stack.item_id);
    if (item && item->render) {
        row.picture = "items/" + stack.item_id + ".tga";
        return row;
    }
    const std::string shape = item && !item->fallback.empty() ? item->fallback : "box";
    row.picture = "item-shape-" + shape;
    row.shape = "item-" + shape;
    return row;
}

std::string PlacesTaken(const Containers::ItemStore& pack) {
    const auto taken = std::ranges::count_if(pack.slots, [](const auto& s) { return !s.empty(); });
    return std::to_string(taken) + " of " + std::to_string(pack.slots.size());
}

std::size_t IndexOf(const ItemSpot& spot) {
    switch (spot.side) {
        case ItemSide::Chest:
            return spot.slot;
        case ItemSide::Pack:
            return UI::ContainerView::kMaxRows + spot.slot;
        case ItemSide::Hand:
            break;
    }
    return UI::ContainerView::kMaxRows + UI::ContainerView::kPackPlaces;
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
    const auto* items = hands.session.Items();
    const auto* packs = hands.session.Packs();
    if (!items || !packs || hands.body == 0)
        return std::nullopt;
    const auto key = World::SessionBodyKey(hands.body);
    const auto* all = hands.session.PlacedContainers();
    const Containers::ContainerComponent* chest = nullptr;
    if (id != ContainerScreen::kPackOnly) {
        const auto* placed = all ? all->Find(id) : nullptr;
        chest = placed ? all->StateOf(*placed) : nullptr;
        if (!chest || std::ranges::all_of(all->Choices(key, *placed), [](const auto& choice) {
                return choice.why_not == Containers::Refusal::OutOfReach;
            }))
            return std::nullopt;
    }
    static const Containers::ContainerDefinitionTable kNone;
    const auto& containers = items->Containers();
    const Containers::OpContext context{items->ContainerTraits(),
                                        containers ? containers->tables->definitions : kNone};
    const auto fits = [&](const Containers::ItemStore& store, const Containers::ItemStack& stack) {
        return Containers::RoomFor(context, store, stack.item_id, 1, stack.state) > 0;
    };

    UI::ContainerView view;
    const auto pack = packs->Of(hands.body);
    const auto* held = hands.session.HeldItemOf(key);
    const auto* props = hands.session.Props();
    const bool prop = props && props->HeldBy(hands.body);
    const bool open = chest && chest->lid == LidState::Open;
    if (chest) {
        view.title = ContainerLabel(chest->definition_id);
        for (const auto& stack : chest->store.slots) {
            view.rows.push_back(DescribeItem(*items, stack));
            const bool moves = open && !stack.empty() && fits(pack, stack);
            view.rows.back().can_move = moves;
            view.can_take_all = view.can_take_all || moves;
        }
        view.load = Kilograms(Containers::StoreMassG(chest->store, context.items)) + " of " +
                    Kilograms(chest->store.max_mass_g) + " kg";
    }
    for (const auto& stack : pack.slots) {
        auto row = DescribeItem(*items, stack);
        if (!stack.empty()) {
            const auto* item = items->FindByContainerId(stack.item_id);
            row.can_move = chest ? open && fits(chest->store, stack) : !held && !prop;
            row.can_eat = item && item->food_milli > 0 &&
                          !item->Spoiled(stack.state, hands.session.GetSimulationTickCount());
        }
        view.pack.push_back(std::move(row));
    }
    view.pack_load = PlacesTaken(pack);
    view.pack_full = std::ranges::none_of(pack.slots, &Containers::ItemStack::empty);
    if (const auto* item = held ? items->FindByType(held->type) : nullptr) {
        view.hand = DescribeItem(*items, {item->container_id, 1, held->state});
        view.hand.can_move = fits(pack, {item->container_id, 1, held->state});
    } else if (held || prop) {
        view.hand = {
            .name = "Something", .count = 1, .picture = "item-shape-box", .shape = "item-box"};
    }
    if (chest && !open)
        view.notice = chest->lid == LidState::Closing ? "It is closing." : "Opening...";
    else if (view.pack_full)
        view.notice = "Your pack is full.";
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
            sound.event = Audio::ActionCue(world::PropHandling::SetDown);
        } else {
            sound.material = std::move(material);
            sound.contact = Audio::SurfaceContact::Impact;
        }
        out.push_back(std::move(sound));
    }
    return out;
}

void PackSounds::Expect(std::string command, world::SessionActionKind kind) {
    if (m_waiting.size() == kMaxWaiting)
        m_waiting.pop_front();
    m_waiting.emplace_back(std::move(command), kind);
}

void PackSounds::Settle(std::span<const Commands::HistoryEntry> results,
                        const std::function<void(world::SessionActionKind)>& heard) {
    for (const auto& entry : results) {
        if (m_waiting.empty())
            return;
        if (entry.name != "pack.use")
            continue;
        std::string line = entry.name;
        for (const auto& argument : entry.arguments)
            line += ' ' + argument;
        const auto waiting = std::ranges::find(
            m_waiting, line, &std::pair<std::string, world::SessionActionKind>::first);
        if (waiting == m_waiting.end())
            continue;
        const auto kind = waiting->second;
        m_waiting.erase(waiting);
        if (entry.result.status == Commands::Status::Ok && heard)
            heard(kind);
    }
}

ContainerHands LocalContainerHands(world::GameSession& session,
                                   VisitClient* visit,
                                   RmlUiManager* ui,
                                   PackSounds* sounds) {
    if (visit)
        return {.session = session,
                .body = visit->body_id(),
                .send =
                    [&session, visit](const ContainerRequest& request) {
                        const auto* all = session.PlacedContainers();
                        if (const auto* placed = all ? all->Find(request.id) : nullptr)
                            (void)visit->AskAt(KindOf(request.act),
                                               Vec3(placed->Position()),
                                               world::ContainerSubject(request));
                    },
                .pack =
                    [&session, visit](const PackRequest& request) {
                        if (const auto at = session.BodyParticipantMotion(
                                World::SessionBodyKey(visit->body_id())))
                            (void)visit->AskAt(
                                KindOf(request.act), at->position, world::PackSubject(request));
                    },
                .pause = kVisitPause};
    // A player's command is queued for the next tick; the result of it is known then.
    const auto submit = [&session, ui](const std::string& command) {
        const auto result = session.SubmitCommand(
            command, {Commands::EntryPoint::Shortcut, Commands::Authority::Authoritative});
        if (ui && result.status != Commands::Status::Queued &&
            result.status != Commands::Status::Ok && !result.message.empty())
            ui->ShowMessage(result.message);
        return result.status;
    };
    return {.session = session,
            .body = LoneAvatar(session),
            .send =
                [submit](const ContainerRequest& request) {
                    static_cast<void>(submit(world::ContainerCommand(request)));
                },
            .pack =
                [submit, sounds](const PackRequest& request) {
                    const auto command = world::PackCommand(request);
                    if (submit(command) == Commands::Status::Queued && sounds)
                        sounds->Expect(command, KindOf(request.act));
                }};
}

void ContainerScreen::Bind(RmlUiManager& ui) {
    const auto on = [&](const char* name, auto act) {
        static_cast<void>(ui.Actions().Set(UI::ActionKey<UI::ButtonCallback>{name}, act));
    };
    on("container.move", [this](const UI::ButtonEvent& event) {
        if (const auto from = UI::ReadSpot(event.value))
            Move(*from);
    });
    on("container.eat", [this](const UI::ButtonEvent& event) {
        if (const auto from = UI::ReadSpot("pack:" + std::string(event.value)))
            Eat(*from);
    });
    on("container.take_all", [this](const UI::ButtonEvent&) { TakeAll(); });
    on("container.close", [this](const UI::ButtonEvent&) { Close(); });
}

void ContainerScreen::Ask(Wanted wanted) {
    if (m_id != 0)
        m_clicks.push_back(wanted);
}

void ContainerScreen::Move(UI::ItemSpot from) {
    const ItemSide other =
        from.side == ItemSide::Pack ? (Chest() ? ItemSide::Chest : ItemSide::Hand) : ItemSide::Pack;
    Move(from, {other});
}

void ContainerScreen::Move(UI::ItemSpot from, UI::ItemSpot to) {
    const auto* seen = m_view.At(from);
    if (!seen || seen->name.empty() || from == to)
        return;
    const bool with_chest = from.side == ItemSide::Chest || to.side == ItemSide::Chest;
    if (with_chest && !Chest())
        return;
    const auto chest = [&](ContainerAct act) {
        Ask(ContainerRequest{act, m_id, from.slot, act == ContainerAct::Store ? 0 : seen->item});
    };
    const auto pack = [&](PackAct act) {
        Ask(PackRequest{.act = act,
                        .slot = from.slot,
                        .to = act == PackAct::Arrange ? to.slot : 0,
                        .item = act == PackAct::Stow ? 0 : seen->item});
    };
    switch (from.side) {
        case ItemSide::Chest:
            if (to.side != ItemSide::Chest) // a chest keeps its own order
                chest(to.side == ItemSide::Pack ? ContainerAct::TakeToPack : ContainerAct::Take);
            break;
        case ItemSide::Pack:
            if (to.side == ItemSide::Chest)
                chest(ContainerAct::PutFromPack);
            else
                pack(to.side == ItemSide::Hand ? PackAct::Hold : PackAct::Arrange);
            break;
        case ItemSide::Hand:
            if (to.side == ItemSide::Chest)
                chest(ContainerAct::Store);
            else
                pack(PackAct::Stow);
            break;
    }
}

void ContainerScreen::Hold(ItemSpot from) {
    Move(from, {ItemSide::Hand});
}

void ContainerScreen::Eat(ItemSpot from) {
    const auto* seen = m_view.At(from);
    if (from.side == ItemSide::Pack && seen && seen->can_eat)
        Ask(PackRequest{.act = PackAct::Eat, .slot = from.slot, .item = seen->item});
}

void ContainerScreen::TakeAll() {
    if (Chest())
        Ask(ContainerRequest{ContainerAct::TakeAll, m_id});
}

void ContainerScreen::Close() {
    m_close = true;
}

void ContainerScreen::Open(const ContainerHands& hands, std::uint32_t id, double now) {
    *this = {};
    m_id = id;
    m_since = now;
    m_next_request = now + hands.pause;
    hands.send({ContainerAct::Open, id});
}

bool ContainerScreen::OpenPack(const ContainerHands& hands) {
    *this = {};
    if (!DescribeContainer(hands, kPackOnly))
        return false;
    m_id = kPackOnly;
    return true;
}

bool ContainerScreen::Update(const ContainerHands& hands, RmlUiManager* ui, double now) {
    auto view = DescribeContainer(hands, m_id);
    if (!view || std::exchange(m_close, false))
        return false;
    if (Chest()) {
        const auto* all = hands.session.PlacedContainers();
        const auto lid = all->StateOf(*all->Find(m_id))->lid;
        const bool shut = lid == LidState::Closed || lid == LidState::Closing;
        if (shut && (m_seen_open || now - m_since > kLidSeconds))
            return false;
        m_seen_open = m_seen_open || !shut;
    }
    while (!m_clicks.empty() && now >= m_next_request) {
        const auto wanted = m_clicks.front();
        m_clicks.pop_front();
        if (const auto* chest = std::get_if<ContainerRequest>(&wanted))
            hands.send(*chest);
        else
            hands.pack(std::get<PackRequest>(wanted));
        if (hands.pause > 0.0)
            m_next_request = now + hands.pause;
    }
    LightArrivals(*view, now);
    if (ui)
        Draw(*ui, *view);
    m_view = std::move(*view);
    return true;
}

void ContainerScreen::LightArrivals(UI::ContainerView& view, double now) {
    const auto light = [&](ItemSpot spot, UI::ContainerView::Row& row) {
        const auto* before = m_view.At(spot);
        auto& until = m_lit_until[IndexOf(spot)];
        if (before && !row.name.empty() && (before->item != row.item || before->count < row.count))
            until = now + kLitSeconds;
        row.lit = !row.name.empty() && now < until;
    };
    if (m_view.pack.empty())
        return; // the first look: all of it lay there before
    for (std::uint32_t slot = 0; slot < view.rows.size(); ++slot)
        light({ItemSide::Chest, slot}, view.rows[slot]);
    for (std::uint32_t slot = 0; slot < view.pack.size(); ++slot)
        light({ItemSide::Pack, slot}, view.pack[slot]);
    light({ItemSide::Hand}, view.hand);
}

void ContainerScreen::Draw(RmlUiManager& ui, const UI::ContainerView& view) {
    // The page can load some frames after it was asked for.
    auto* rows = ui.HostedElement("container_slots");
    auto* page = rows ? rows->GetOwnerDocument() : nullptr;
    if (!page)
        return;
    const bool drawn = rows->HasAttribute("data-drawn");
    if (!drawn || view != m_view)
        UI::DrawContainer(*page, view);
    if (drawn)
        return;
    rows->SetAttribute("data-drawn", "");
    UI::BindContainer(*page,
                      {.drop = [this](ItemSpot from, ItemSpot to) { Move(from, to); },
                       .hold = [this](ItemSpot from) { Hold(from); },
                       .eat = [this](ItemSpot from) { Eat(from); },
                       .take_all =
                           [this] {
                               TakeAll();
                           }});
}

void ContainerScreen::Leave(const ContainerHands& hands) {
    if (Chest() && DescribeContainer(hands, m_id))
        hands.send({ContainerAct::Close, m_id});
    *this = {};
}

bool ContainerScreen::CanPutAway(const ContainerHands& hands) {
    const auto* all = hands.session.PlacedContainers();
    const auto key = World::SessionBodyKey(hands.body);
    return all && hands.body && all->Within(key) && hands.session.HeldItemOf(key);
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
