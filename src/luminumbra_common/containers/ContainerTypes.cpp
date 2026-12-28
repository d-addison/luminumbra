#include "ContainerTypes.h"

#include <algorithm>
#include <limits>
#include <set>
#include <vector>

#include <nlohmann/json.hpp>

namespace Luminumbra::Containers {
namespace {
using Json = nlohmann::json;

bool Lower(char c) {
    return c >= 'a' && c <= 'z';
}
bool Digit(char c) {
    return c >= '0' && c <= '9';
}
bool NameBody(std::string_view s, std::size_t max_bytes) {
    if (s.empty() || s.size() > max_bytes || !Lower(s.front()))
        return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return Lower(c) || Digit(c) || c == '_'; });
}

constexpr std::uint64_t kMaxLimit = std::uint64_t{1} << 40;

bool ReadUnsigned(const Json& value, std::uint64_t lo, std::uint64_t hi, std::uint64_t& out) {
    if (!value.is_number_unsigned())
        return false;
    out = value.get<std::uint64_t>();
    return out >= lo && out <= hi;
}

bool KeysAre(const Json& object,
             std::initializer_list<std::string_view> required,
             std::initializer_list<std::string_view> optional) {
    if (!object.is_object())
        return false;
    for (const auto key : required)
        if (!object.contains(std::string(key)))
            return false;
    for (auto entry = object.begin(); entry != object.end(); ++entry) {
        const std::string& key = entry.key();
        const auto matches = [&](std::string_view name) {
            return name == key;
        };
        if (!std::any_of(required.begin(), required.end(), matches) &&
            !std::any_of(optional.begin(), optional.end(), matches))
            return false;
    }
    return true;
}

bool ReadTagList(const Json& value, std::vector<std::string>& out) {
    if (!value.is_array() || value.size() > kMaxTags)
        return false;
    std::vector<std::string> tags;
    for (const auto& entry : value) {
        if (!entry.is_string() || !IsValidTag(entry.get_ref<const std::string&>()))
            return false;
        tags.push_back(entry.get<std::string>());
    }
    std::set<std::string> unique(tags.begin(), tags.end());
    if (unique.size() != tags.size())
        return false;
    out = std::move(tags);
    return true;
}

bool ReadCue(const Json& value, CueRef& out) {
    if (!KeysAre(value, {}, {"event", "fallback"}))
        return false;
    CueRef cue = out;
    if (value.contains("event")) {
        if (!value.at("event").is_string() || !IsValidId(value.at("event").get<std::string>()))
            return false;
        cue.event = value.at("event").get<std::string>();
    }
    if (value.contains("fallback")) {
        if (!value.at("fallback").is_string() ||
            !IsValidId(value.at("fallback").get<std::string>()))
            return false;
        cue.fallback = value.at("fallback").get<std::string>();
    }
    out = std::move(cue);
    return true;
}

bool HasTag(const std::vector<std::string>& tags, const std::string& tag) {
    return std::find(tags.begin(), tags.end(), tag) != tags.end();
}
} // namespace

bool IsValidId(std::string_view id) {
    return NameBody(id, kMaxIdBytes);
}
bool IsValidTag(std::string_view tag) {
    return NameBody(tag, kMaxTagBytes);
}
bool IsValidNodeName(std::string_view name) {
    return !name.empty() && name.size() <= kMaxNodeNameBytes &&
           std::all_of(name.begin(), name.end(), [](char c) {
               return Lower(c) || Digit(c) || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' ||
                      c == ':' || c == '-';
           });
}

bool ItemTraitsTable::Add(std::string id, ItemTraits traits, std::string& error) {
    if (!IsValidId(id)) {
        error = "item id is not [a-z][a-z0-9_]{0,63}: " + id;
        return false;
    }
    if (m_items.contains(id)) {
        error = "duplicate item id: " + id;
        return false;
    }
    if (traits.max_stack == 0 || traits.max_stack > kMaxStackCount ||
        ((traits.state_kind == ItemStateKind::Condition ||
          traits.state_kind == ItemStateKind::Cell ||
          traits.state_kind == ItemStateKind::SocketTool) &&
         traits.max_stack != 1) ||
        (traits.state_kind == ItemStateKind::SocketTool) != !traits.socket_item.empty() ||
        (traits.state_kind == ItemStateKind::SocketTool && !IsValidId(traits.socket_item)) ||
        traits.tags.size() > kMaxTags) {
        error = "item stack limit or tag count out of range: " + id;
        return false;
    }
    for (const auto& tag : traits.tags) {
        if (!IsValidTag(tag)) {
            error = "invalid item tag on " + id;
            return false;
        }
    }
    std::sort(traits.tags.begin(), traits.tags.end());
    if (std::adjacent_find(traits.tags.begin(), traits.tags.end()) != traits.tags.end()) {
        error = "duplicate item tag on " + id;
        return false;
    }
    m_items.emplace(std::move(id), std::move(traits));
    error.clear();
    return true;
}

const ItemTraits* ItemTraitsTable::Find(std::string_view id) const {
    const auto it = m_items.find(id);
    return it == m_items.end() ? nullptr : &it->second;
}

bool ParseContainerDefinition(const Json& object,
                              std::string_view part_id,
                              ContainerDefinition& out,
                              std::string& error) {
    const auto refuse = [&](const char* what) {
        error = std::string("container ") + std::string(part_id) + ": " + what;
        return false;
    };
    if (!IsValidId(part_id))
        return refuse("part id is not [a-z][a-z0-9_]{0,63}");
    if (!KeysAre(
            object,
            {"slots", "max_mass_g", "max_volume_ml", "access"},
            {"allowed_tags", "denied_tags", "articulation", "settle_ticks", "cues", "lockable"}))
        return refuse("missing or unknown key");
    ContainerDefinition def;
    def.id = std::string(part_id);
    std::uint64_t value = 0;
    if (!ReadUnsigned(object.at("slots"), 1, kMaxSlots, value))
        return refuse("slots must be an integer in 1..64");
    def.slots = static_cast<std::uint32_t>(value);
    if (!ReadUnsigned(object.at("max_mass_g"), 1, kMaxLimit, def.max_mass_g))
        return refuse("max_mass_g must be an integer in 1..2^40");
    if (!ReadUnsigned(object.at("max_volume_ml"), 1, kMaxLimit, def.max_volume_ml))
        return refuse("max_volume_ml must be an integer in 1..2^40");
    const auto& access = object.at("access");
    if (!KeysAre(access, {"frame"}, {"radius_mm"}) || !access.at("frame").is_string() ||
        !IsValidNodeName(access.at("frame").get<std::string>()))
        return refuse("access needs a valid frame name and optional radius_mm");
    def.access_frame = access.at("frame").get<std::string>();
    if (access.contains("radius_mm")) {
        if (!ReadUnsigned(access.at("radius_mm"), 1, kMaxAccessRadiusMm, value))
            return refuse("access.radius_mm must be an integer in 1..10000");
        def.access_radius_mm = static_cast<std::uint32_t>(value);
    }
    if (object.contains("allowed_tags") &&
        !ReadTagList(object.at("allowed_tags"), def.allowed_tags))
        return refuse("allowed_tags must be unique valid tags (at most 16)");
    if (object.contains("denied_tags") && !ReadTagList(object.at("denied_tags"), def.denied_tags))
        return refuse("denied_tags must be unique valid tags (at most 16)");
    for (const auto& tag : def.allowed_tags)
        if (HasTag(def.denied_tags, tag))
            return refuse("a tag is both allowed and denied");
    if (object.contains("articulation")) {
        const auto& node = object.at("articulation");
        if (!node.is_string() || !IsValidNodeName(node.get<std::string>()))
            return refuse("articulation must be a plain node name");
        def.articulation = node.get<std::string>();
    }
    if (object.contains("settle_ticks")) {
        const auto& settle = object.at("settle_ticks");
        if (!KeysAre(settle, {}, {"open", "close"}))
            return refuse("settle_ticks takes open and close only");
        if (settle.contains("open")) {
            if (!ReadUnsigned(settle.at("open"), 0, kMaxSettleTicks, value))
                return refuse("settle_ticks.open must be an integer in 0..120");
            def.open_settle_ticks = static_cast<std::uint32_t>(value);
        }
        if (settle.contains("close")) {
            if (!ReadUnsigned(settle.at("close"), 0, kMaxSettleTicks, value))
                return refuse("settle_ticks.close must be an integer in 0..120");
            def.close_settle_ticks = static_cast<std::uint32_t>(value);
        }
    }
    if (object.contains("cues")) {
        const auto& cues = object.at("cues");
        if (!KeysAre(cues, {}, {"open", "close", "refuse", "lock"}))
            return refuse("cues takes open, close, refuse and lock only");
        if ((cues.contains("open") && !ReadCue(cues.at("open"), def.open_cue)) ||
            (cues.contains("close") && !ReadCue(cues.at("close"), def.close_cue)) ||
            (cues.contains("refuse") && !ReadCue(cues.at("refuse"), def.refuse_cue)) ||
            (cues.contains("lock") && !ReadCue(cues.at("lock"), def.lock_cue)))
            return refuse("a cue needs valid event/fallback names");
    }
    if (object.contains("lockable")) {
        if (!object.at("lockable").is_boolean())
            return refuse("lockable must be a boolean");
        def.lockable = object.at("lockable").get<bool>();
    }
    if (def.articulation.empty() && (def.open_settle_ticks != 0 || def.close_settle_ticks != 0))
        return refuse("settle_ticks need an articulation node to settle");
    out = std::move(def);
    error.clear();
    return true;
}

bool ContainerDefinitionTable::Add(ContainerDefinition definition, std::string& error) {
    if (!IsValidId(definition.id)) {
        error = "container definition id is invalid";
        return false;
    }
    if (m_definitions.contains(definition.id)) {
        error = "duplicate container definition: " + definition.id;
        return false;
    }
    m_definitions.emplace(definition.id, std::move(definition));
    error.clear();
    return true;
}

const ContainerDefinition* ContainerDefinitionTable::Find(std::string_view id) const {
    const auto it = m_definitions.find(id);
    return it == m_definitions.end() ? nullptr : &it->second;
}

bool ContainerDefinitionTable::AddFromKitJson(const Json& kit, std::string& error) {
    if (!kit.is_object() || !kit.contains("parts") || !kit.at("parts").is_array()) {
        error = "kit has no parts array";
        return false;
    }
    ContainerDefinitionTable candidate = *this;
    for (const auto& part : kit.at("parts")) {
        if (!part.is_object() || !part.contains("id") || !part.at("id").is_string()) {
            error = "kit part has no string id";
            return false;
        }
        if (!part.contains("container"))
            continue;
        ContainerDefinition def;
        if (!ParseContainerDefinition(
                part.at("container"), part.at("id").get_ref<const std::string&>(), def, error))
            return false;
        if (!candidate.Add(std::move(def), error))
            return false;
    }
    *this = std::move(candidate);
    error.clear();
    return true;
}

ItemStore MakeStore(std::uint32_t slots, std::uint64_t max_mass_g, std::uint64_t max_volume_ml) {
    ItemStore store;
    store.slots.assign(slots, ItemStack{});
    store.max_mass_g = max_mass_g;
    store.max_volume_ml = max_volume_ml;
    return store;
}

ContainerComponent MakeContainer(const ContainerDefinition& definition) {
    ContainerComponent c;
    c.definition_id = definition.id;
    c.store = MakeStore(definition.slots, definition.max_mass_g, definition.max_volume_ml);
    c.store.allowed_tags = definition.allowed_tags;
    c.store.denied_tags = definition.denied_tags;
    return c;
}

bool ContainerComponent::SameState(const ContainerComponent& other) const {
    return definition_id == other.definition_id && store == other.store && lid == other.lid &&
           settle_remaining == other.settle_remaining && locked == other.locked &&
           lock_code == other.lock_code && charge_since_tick == other.charge_since_tick;
}

namespace {
// Mass or volume of one stack: the units themselves plus the cell installed in a socketed tool.
template<class Field>
std::uint64_t StackCost(const ItemStack& stack, const ItemTraitsTable& traits, Field field) {
    const auto* item = traits.Find(stack.item_id);
    if (item == nullptr) {
        return 0;
    }
    std::uint64_t total = static_cast<std::uint64_t>(item->*field) * stack.count;
    if (stack.state.cell.present() && item->state_kind == ItemStateKind::SocketTool) {
        if (const auto* cell = traits.Find(item->socket_item)) {
            total += cell->*field;
        }
    }
    return total;
}
} // namespace

std::uint64_t StoreMassG(const ItemStore& store, const ItemTraitsTable& traits) {
    std::uint64_t total = 0;
    for (const auto& stack : store.slots) {
        if (!stack.empty())
            total += StackCost(stack, traits, &ItemTraits::mass_g);
    }
    return total;
}

std::uint64_t StoreVolumeMl(const ItemStore& store, const ItemTraitsTable& traits) {
    std::uint64_t total = 0;
    for (const auto& stack : store.slots) {
        if (!stack.empty())
            total += StackCost(stack, traits, &ItemTraits::volume_ml);
    }
    return total;
}

bool HasDuplicateSerial(const ItemStore& store) {
    std::vector<std::uint64_t> serials;
    for (const auto& stack : store.slots) {
        for (const std::uint64_t serial : {stack.state.tool_serial, stack.state.cell.serial}) {
            if (serial != 0)
                serials.push_back(serial);
        }
    }
    std::ranges::sort(serials);
    return std::ranges::adjacent_find(serials) != serials.end();
}

bool SharesSerial(const ItemStore& store, const ItemState& state) {
    return std::ranges::any_of(store.slots, [&](const ItemStack& stack) {
        const auto same = [&](std::uint64_t mine) {
            return mine != 0 &&
                   (mine == stack.state.tool_serial || mine == stack.state.cell.serial);
        };
        return same(state.tool_serial) || same(state.cell.serial);
    });
}

bool ClaimSerials(const ItemState& state,
                  std::uint64_t cursor,
                  std::uint64_t tick,
                  std::set<std::uint64_t>& identities) {
    if (state.cell.last_turn_plus_one > tick + 1) {
        return false;
    }
    for (const std::uint64_t serial : {state.tool_serial, state.cell.serial}) {
        if (serial != 0 && (serial >= cursor || !identities.insert(serial).second)) {
            return false;
        }
    }
    return true;
}

bool ClaimSerials(const ItemStore& store,
                  std::uint64_t cursor,
                  std::uint64_t tick,
                  std::set<std::uint64_t>& identities) {
    return std::ranges::all_of(store.slots, [&](const ItemStack& stack) {
        return ClaimSerials(stack.state, cursor, tick, identities);
    });
}

} // namespace Luminumbra::Containers
