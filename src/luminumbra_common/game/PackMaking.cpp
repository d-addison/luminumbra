#include "PackMaking.h"

#include "../containers/ContainerOps.h"
#include "ItemCatalogue.h"

#include <algorithm>
#include <utility>

namespace luminumbra::game {
namespace {
using Luminumbra::Containers::ItemStack;
using Luminumbra::Containers::ItemStore;

Luminumbra::Containers::OpContext Context(const ItemCatalogue& items) {
    static const Luminumbra::Containers::ContainerDefinitionTable kNoContainers;
    return {items.ContainerTraits(), kNoContainers};
}

// Takes `count` units of an item from the places that hold it, the lowest place first.
bool TakeUnits(ItemStore& store, const std::string& item_id, std::uint32_t count) {
    for (auto& stack : store.slots) {
        if (count == 0)
            break;
        if (stack.empty() || stack.item_id != item_id)
            continue;
        const auto taken = (std::min)(count, stack.count);
        stack.Remove(taken);
        count -= taken;
    }
    return count == 0;
}

} // namespace

std::optional<std::size_t>
FindTool(const ItemCatalogue& items, const ItemStore& store, std::string_view action) {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < store.slots.size(); ++i) {
        const auto& stack = store.slots[i];
        if (stack.empty())
            continue;
        const auto* item = items.FindByContainerId(stack.item_id);
        if (!item || item->kind != ItemKind::Tool || item->tool_action != action)
            continue;
        if (!best || stack.state.condition > store.slots[*best].state.condition)
            best = i;
    }
    return best;
}

MakeRefusal Make(const ItemCatalogue& items,
                 const MakeRecipe& recipe,
                 bool fire_near,
                 std::uint64_t tick,
                 ItemStore& store) {
    if (recipe.place == MakePlace::Fire && !fire_near)
        return MakeRefusal::NeedsFire;
    std::optional<std::size_t> tool;
    if (!recipe.tool.empty()) {
        tool = FindTool(items, store, recipe.tool);
        if (!tool)
            return MakeRefusal::NeedsTool;
    }
    ItemStore work = store;
    for (const auto& input : recipe.inputs)
        if (!TakeUnits(work, input.item_id, input.count))
            return MakeRefusal::Missing;
    if (tool) {
        // The inputs are plain items, so no place of the tool has moved.
        auto& worn = work.slots[*tool];
        const auto* item = items.FindByContainerId(worn.item_id);
        worn.state = AfterUse(*item, worn.state, true);
    }
    const auto* made = items.FindByContainerId(recipe.output.item_id);
    if (!made)
        return MakeRefusal::NoRoom;
    if (Luminumbra::Containers::Insert(Context(items),
                                       work,
                                       recipe.output.item_id,
                                       recipe.output.count,
                                       made->NewState(tick)) !=
        Luminumbra::Containers::Refusal::None)
        return MakeRefusal::NoRoom;
    store = std::move(work);
    return MakeRefusal::None;
}

RepairRefusal
Repair(const ItemCatalogue& items, std::uint32_t gain, std::size_t slot, ItemStore& store) {
    if (slot >= store.slots.size() || store.slots[slot].empty())
        return RepairRefusal::NothingThere;
    const auto* tool = items.FindByContainerId(store.slots[slot].item_id);
    if (!tool || tool->kind != ItemKind::Tool || tool->repair_material.empty())
        return RepairRefusal::NotATool;
    if (store.slots[slot].state.condition >= 100)
        return RepairRefusal::Whole;
    const auto* material = items.FindByName(tool->repair_material);
    if (!material)
        return RepairRefusal::NotATool;
    ItemStore work = store;
    if (!TakeUnits(work, material->container_id, 1))
        return RepairRefusal::Missing;
    auto& mended = work.slots[slot];
    mended.state.condition = static_cast<std::uint8_t>(
        (std::min)(100u, static_cast<std::uint32_t>(mended.state.condition) + gain));
    store = std::move(work);
    return RepairRefusal::None;
}

std::uint32_t WorkTicksWithTool(std::uint32_t hand_ticks, std::uint32_t condition) {
    const auto speed = WorkSpeedMilli(condition);
    return (hand_ticks * 500u + speed - 1u) / speed;
}

} // namespace luminumbra::game
