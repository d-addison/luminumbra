#include "GpuTimestamps.h"

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;

GpuTimestamps::GpuTimestamps(Diligent::IRenderDevice& device, Diligent::IDeviceContext& context)
    : state_(std::make_shared<State>()) {
    state_->device = &device;
    state_->context = &context;
}

bool GpuTimestamps::supported() const {
    return state_->device->GetDeviceInfo().Features.TimestampQueries ==
           DEVICE_FEATURE_STATE_ENABLED;
}

void GpuTimestamps::create(Query* queries, int count) {
    for (int i = 0; i < count; ++i) {
        queries[i] = 0;
        if (!supported())
            continue;
        QueryDesc desc;
        desc.Name = "Pass timestamp";
        desc.Type = QUERY_TYPE_TIMESTAMP;
        Slot slot;
        state_->device->CreateQuery(desc, &slot.query);
        if (!slot.query)
            continue;
        std::size_t index = 0;
        while (index < state_->slots.size() && state_->slots[index].query)
            ++index;
        if (index == state_->slots.size())
            state_->slots.emplace_back();
        state_->slots[index] = slot;
        queries[i] = static_cast<Query>(index + 1);
    }
}

void GpuTimestamps::destroy(const Query* queries, int count) {
    for (int i = 0; i < count; ++i)
        if (auto* slot = find(queries[i]))
            *slot = {};
}

GpuTimestamps::Slot* GpuTimestamps::find(Query query) const {
    if (query == 0 || query > state_->slots.size())
        return nullptr;
    auto& slot = state_->slots[query - 1];
    return slot.query ? &slot : nullptr;
}

void GpuTimestamps::stamp(Query query) {
    if (auto* slot = find(query)) {
        // A timestamp has no beginning. Diligent accepts only the end.
        state_->context->EndQuery(slot->query);
        slot->stamped = true;
    }
}

bool GpuTimestamps::read(Query query, Diligent::QueryDataTimestamp& data) const {
    // Diligent treats reading a query that was never stamped as an error.
    auto* slot = find(query);
    return slot && slot->stamped && slot->query->GetData(&data, sizeof(data), false);
}

bool GpuTimestamps::available(Query query) const {
    QueryDataTimestamp data;
    return read(query, data);
}

std::uint64_t GpuTimestamps::result(Query query) const {
    QueryDataTimestamp data;
    return read(query, data) ? ticks_to_ns(data.Counter, data.Frequency) : 0;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
