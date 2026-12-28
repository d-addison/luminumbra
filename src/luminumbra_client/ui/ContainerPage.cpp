#include "ContainerPage.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

namespace Luminumbra::Client::UI {
namespace {

struct SideOfPage {
    ItemSide side;
    std::string_view name;
    std::uint32_t places;
};
constexpr std::array kSides = {SideOfPage{ItemSide::Chest, "chest", ContainerView::kMaxRows},
                               SideOfPage{ItemSide::Pack, "pack", ContainerView::kPackPlaces},
                               SideOfPage{ItemSide::Hand, "hand", 1}};

std::string IdOf(const ItemSpot& spot) {
    const auto side = std::ranges::find(kSides, spot.side, &SideOfPage::side);
    return std::string(side->name) + "_" + std::to_string(spot.slot);
}

void Write(Rml::ElementDocument& page, const std::string& id, const std::string& text) {
    if (auto* element = page.GetElementById(id)) {
        element->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
        element->SetClass("hidden", text.empty());
    }
}

void Hide(Rml::ElementDocument& page, const std::string& id, bool hidden) {
    if (auto* element = page.GetElementById(id))
        element->SetClass("hidden", hidden);
}

void DrawPlace(Rml::ElementDocument& page,
               const ItemSpot& spot,
               const ContainerView::Row* row,
               bool chest_shown) {
    const std::string id = IdOf(spot);
    Hide(page, id, row == nullptr);
    if (!row)
        return;
    const bool empty = row->name.empty();
    if (auto* cell = page.GetElementById(id + "_move")) {
        cell->SetClass("slot-empty", empty);
        // A chest place that a click cannot empty. In the pack, dragging still works.
        cell->SetClass("slot-off", !empty && chest_shown && !row->can_move);
        cell->SetClass("slot-lit", row->lit);
    }
    Write(page, id + "_name", row->name);
    Write(page, id + "_count", row->count > 1 ? std::to_string(row->count) : "");
    if (auto* picture = page.GetElementById(id + "_picture")) {
        picture->SetClassNames("slot-picture " + row->shape + (empty ? " hidden" : ""));
        if (!row->picture.empty())
            picture->SetAttribute("src", row->picture);
    }
    Hide(page, id + "_eat", !row->can_eat);
}

// The place that an element of the page belongs to.
std::optional<ItemSpot> SpotOf(const Rml::Element* element) {
    for (; element; element = element->GetParentNode())
        if (const auto spot = ReadSpot(element->GetId()))
            return spot;
    return std::nullopt;
}

// Where something dropped here goes. Beside the places of the other side, it goes to that side.
std::optional<ItemSpot> DropSpot(const ItemSpot& from, const Rml::Element* element) {
    if (const auto spot = SpotOf(element))
        return spot;
    for (; element; element = element->GetParentNode()) {
        if (element->GetId() == "container_chest" && from.side != ItemSide::Chest)
            return ItemSpot{ItemSide::Chest};
        if (element->GetId() == "container_pack" && from.side != ItemSide::Pack)
            return ItemSpot{ItemSide::Pack};
    }
    return std::nullopt;
}

bool FocusPlace(Rml::ElementDocument& page, const ItemSpot& spot, bool visible) {
    const auto* place = page.GetElementById(IdOf(spot));
    auto* cell = page.GetElementById(IdOf(spot) + "_move");
    return place && !place->IsClassSet("hidden") && cell && cell->Focus(visible);
}

class PageListener final : public Rml::EventListener {
public:
    explicit PageListener(ContainerPageActions actions)
        : m_actions(std::move(actions)) {}

    void ProcessEvent(Rml::Event& event) override {
        if (event.GetId() == Rml::EventId::Dragdrop) {
            const auto* dragged =
                static_cast<Rml::Element*>(event.GetParameter<void*>("drag_element", nullptr));
            const auto from = SpotOf(dragged);
            if (!from)
                return;
            const auto to = DropSpot(*from, event.GetTargetElement());
            if (to && *from != *to)
                m_actions.drop(*from, *to);
            return;
        }
        if (Key(event))
            event.StopPropagation(); // the page's own meaning of the key wins
    }
    void OnDetach(Rml::Element* /*element*/) override {
        if (--m_events == 0)
            delete this;
    }

    static constexpr std::array kEvents = {Rml::EventId::Dragdrop, Rml::EventId::Keydown};

private:
    bool Key(Rml::Event& event) {
        auto* page = event.GetTargetElement()->GetOwnerDocument();
        auto* context = page ? page->GetContext() : nullptr;
        const auto spot = context ? SpotOf(context->GetFocusElement()) : std::nullopt;
        switch (event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN)) {
            case Rml::Input::KI_TAB:
                return FocusPlace(
                    *page,
                    {spot && spot->side == ItemSide::Chest ? ItemSide::Pack : ItemSide::Chest},
                    true);
            case Rml::Input::KI_X:
                m_actions.take_all();
                return true;
            case Rml::Input::KI_E:
                if (spot)
                    m_actions.eat(*spot);
                return true;
            case Rml::Input::KI_H:
                if (spot)
                    m_actions.hold(*spot);
                return true;
            default:
                return false;
        }
    }

    ContainerPageActions m_actions;
    std::size_t m_events = kEvents.size();
};

} // namespace

std::optional<ItemSpot> ReadSpot(std::string_view text) {
    for (const auto& side : kSides) {
        if (!text.starts_with(side.name))
            continue;
        const auto rest = text.substr(side.name.size());
        if (rest.empty() || (rest.front() != ':' && rest.front() != '_'))
            continue;
        std::uint32_t slot = 0;
        const char* const end = rest.data() + rest.size();
        const auto read = std::from_chars(rest.data() + 1, end, slot);
        const bool whole = read.ptr == end || (rest.front() == '_' && *read.ptr == '_');
        if (read.ec == std::errc{} && whole && slot < side.places)
            return ItemSpot{side.side, slot};
    }
    return std::nullopt;
}

const ContainerView::Row* ContainerView::At(const ItemSpot& spot) const {
    if (spot.side == ItemSide::Hand)
        return &hand;
    const auto& places = spot.side == ItemSide::Chest ? rows : pack;
    return spot.slot < places.size() ? &places[spot.slot] : nullptr;
}

void DrawContainer(Rml::ElementDocument& page, const ContainerView& view) {
    const bool chest = !view.title.empty();
    Hide(page, "container_chest", !chest);
    Hide(page, "container_take_all", !chest);
    Write(page, "container_title", view.title);
    for (const auto& side : kSides)
        for (std::uint32_t slot = 0; slot < side.places; ++slot)
            DrawPlace(page, {side.side, slot}, view.At({side.side, slot}), chest);
    Write(page, "container_load", view.load);
    Write(page, "container_pack_load", view.pack_load);
    Write(page, "container_notice", view.notice);
    if (auto* pack = page.GetElementById("container_pack"))
        pack->SetClass("slot-full", view.pack_full);
    if (auto* all = page.GetElementById("container_take_all")) {
        if (view.can_take_all)
            all->RemoveAttribute("disabled");
        else
            all->SetAttribute("disabled", "");
    }
}

void BindContainer(Rml::ElementDocument& page, ContainerPageActions actions) {
    auto* listener = new PageListener(std::move(actions));
    for (const auto event : PageListener::kEvents)
        page.AddEventListener(event, listener);
    if (!FocusPlace(page, {ItemSide::Chest}, false))
        static_cast<void>(FocusPlace(page, {ItemSide::Pack}, false));
}

} // namespace Luminumbra::Client::UI
