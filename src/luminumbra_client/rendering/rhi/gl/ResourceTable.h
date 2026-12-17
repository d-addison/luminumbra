#pragma once

#include "../../RenderResourceHandles.h"

#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

// Private to the immediate GL implementation. Registries sharing a context
// have independent device cookies, including after destruction/address reuse.
class ResourceTable {
public:
    struct Slot {
        u32 object;
        ResourceKind kind;
        ViewDimension dimension;
        u32 generation;
        std::string import_name; // Empty for registry storage.
        std::size_t buffer_bytes = 0;
    };

    BufferHandle insert_buffer(u32 object, std::size_t bytes) {
        auto handle = insert<ResourceKind::Buffer>(object);
        if (handle)
            m_slots[handle.m_slot].buffer_bytes = bytes;
        return handle;
    }

    template<ResourceKind K>
    const Slot* find(Handle<K> handle) const {
        if (handle.m_device != m_device || handle.m_slot >= m_slots.size())
            return nullptr;
        const auto& slot = m_slots[handle.m_slot];
        if (slot.object == 0 || slot.kind != K || handle.m_generation != slot.generation)
            return nullptr;
        return &slot;
    }

    // Index backend metadata only after validating the handle with find().
    std::size_t index(const Slot& slot) const {
        return static_cast<std::size_t>(&slot - m_slots.data());
    }

    template<ResourceKind K>
    Handle<K> insert(u32 object,
                     ViewDimension dimension = ViewDimension::Image2D,
                     std::string_view import_name = {}) {
        if (object == 0)
            return {};
        u32 index = 0;
        while (index < m_slots.size() && m_slots[index].object != 0)
            ++index;
        if (index == m_slots.size())
            m_slots.emplace_back();
        auto& slot = m_slots[index];
        slot = {object, K, dimension, next_generation(), std::string(import_name)};
        return {m_device, index, slot.generation};
    }

    template<ResourceKind K>
    Handle<K> imported(std::string_view name) const {
        for (u32 i = 0; i < m_slots.size(); ++i) {
            const auto& slot = m_slots[i];
            if (slot.kind == K && slot.object && !slot.import_name.empty() &&
                slot.import_name == name)
                return {m_device, i, slot.generation};
        }
        return {};
    }

    // Stable imports avoid allocations when a context builder repeats a binding.
    // Replacing or unbinding one invalidates its previous token immediately.
    template<ResourceKind K>
    Handle<K>
    borrow(std::string_view name, u32 object, ViewDimension dimension = ViewDimension::Image2D) {
        if (name.empty())
            return {};
        for (u32 i = 0; i < m_slots.size(); ++i) {
            auto& slot = m_slots[i];
            if (slot.kind != K || slot.import_name != name)
                continue;
            if (slot.object != object || slot.dimension != dimension) {
                slot.object = object;
                slot.dimension = dimension;
                slot.generation = next_generation();
            }
            return object ? Handle<K>{m_device, i, slot.generation} : Handle<K>{};
        }
        return insert<K>(object, dimension, name);
    }

    template<ResourceKind K>
    void retire(Handle<K> handle) {
        auto& slot = m_slots[handle.m_slot];
        slot.object = 0;
        slot.import_name.clear();
        slot.generation = next_generation();
    }

    // Some legacy context fields alias an owned object under another name.
    template<ResourceKind K>
    void retire_aliases(Handle<K>, u32 object) {
        for (auto& slot : m_slots) {
            if (slot.kind == K && slot.object == object) {
                slot.object = 0;
                slot.import_name.clear();
                slot.generation = next_generation();
            }
        }
    }

    template<ResourceKind K>
    void replace(Handle<K>& handle, u32 object) {
        auto& slot = m_slots[handle.m_slot];
        slot.object = object;
        slot.generation = next_generation();
        handle.m_generation = slot.generation;
    }

    void restore(ResourceTable& saved) noexcept {
        if (m_device != saved.m_device)
            return;
        // The generation counter is never rolled back. Keep unchanged
        // bindings stable, including the frozen aerial volume.
        for (std::size_t i = 0; i < saved.m_slots.size(); ++i) {
            auto& slot = saved.m_slots[i];
            if (i >= m_slots.size() || slot.generation != m_slots[i].generation)
                slot.generation = next_generation();
        }
        m_slots.swap(saved.m_slots);
    }

    void reset() {
        m_slots.clear();
        m_device = next_device();
        m_generation = 0;
    }

private:
    static u64 next_device() {
        static std::atomic<u64> next{1};
        const auto device = next.fetch_add(1, std::memory_order_relaxed);
        if (device == 0)
            std::abort();
        return device;
    }
    u32 next_generation() {
        if (++m_generation == 0)
            std::abort();
        return m_generation;
    }
    u64 m_device = next_device();
    u32 m_generation = 0;
    std::vector<Slot> m_slots;
};

// A native owner and its validation data are published and retired as one
// generation. Keep large, kind-specific records out of every general slot.
template<ResourceKind Kind, class Record>
class ResourcePool {
public:
    Handle<Kind> insert(u32 name, std::unique_ptr<Record> record) {
        auto handle = table_.insert<Kind>(name);
        if (!handle)
            return {};
        const auto index = table_.index(*table_.find(handle));
        try {
            if (index == records_.size())
                records_.emplace_back();
        } catch (...) {
            table_.retire(handle);
            throw;
        }
        records_[index] = std::move(record);
        return handle;
    }

    const Record* find(Handle<Kind> handle) const {
        const auto* slot = table_.find(handle);
        return slot ? records_[table_.index(*slot)].get() : nullptr;
    }

    void retire(Handle<Kind> handle) {
        if (const auto* slot = table_.find(handle)) {
            const auto index = table_.index(*slot);
            table_.retire(handle);
            records_[index].reset();
        }
    }

private:
    ResourceTable table_;
    std::vector<std::unique_ptr<Record>> records_;
};

} // namespace Luminumbra::Rendering::Rhi
