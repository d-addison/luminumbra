#include "FullscreenDevice.h"

#include "Fence.h"

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

class ReadbackVk final : public ReadbackSlots {
public:
    ReadbackVk(DeviceVk& device, const ComputeStore& buffers)
        : device_(device)
        , buffers_(buffers) {}
    ~ReadbackVk() override {
        for (auto& slot : slots_)
            unmap(slot);
    }

    bool allocate(std::size_t bytes, std::size_t count) {
        FenceDesc fence;
        fence.Name = "Readback";
        device_.device().CreateFence(fence, &fence_);
        BufferDesc desc;
        desc.Name = "Readback slot";
        desc.Size = bytes;
        desc.Usage = USAGE_STAGING;
        desc.CPUAccessFlags = CPU_ACCESS_READ;
        slots_.resize(count);
        for (auto& slot : slots_) {
            device_.device().CreateBuffer(desc, nullptr, &slot.buffer);
            if (!slot.buffer)
                return false;
        }
        return fence_ != nullptr;
    }

    bool copy(std::size_t index,
              BufferHandle source,
              std::size_t from,
              std::size_t to,
              std::size_t bytes) override {
        if (!device_.loss().empty())
            return false;
        auto& slot = slots_[index];
        const auto* known = buffers_.find(source);
        const auto size = known ? known->buffer->GetDesc().Size : 0;
        const auto room = slot.buffer->GetDesc().Size;
        if (from > size || bytes > size - from || to > room || bytes > room - to)
            return false;
        unmap(slot);
        constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        device_.context().CopyBuffer(
            known->buffer, from, transition, slot.buffer, to, bytes, transition);
        return true;
    }

    // The work is handed over with the rest of the frame. Doing it here could split a
    // query or a debug group in two.
    void submit(std::size_t index) override {
        slots_[index].signal = ++signals_;
        device_.context().EnqueueSignal(fence_, signals_);
    }

    const void* finished(std::size_t index) override {
        // What a lost device left in its memory means nothing.
        if (!device_.loss().empty())
            return nullptr;
        auto& slot = slots_[index];
        if (!slot.mapped && slot.signal && fence_->GetCompletedValue() >= slot.signal)
            device_.context().MapBuffer(slot.buffer, MAP_READ, MAP_FLAG_DO_NOT_WAIT, slot.mapped);
        return slot.mapped;
    }

private:
    struct Slot {
        RefCntAutoPtr<IBuffer> buffer;
        PVoid mapped = nullptr;
        Uint64 signal = 0;
    };
    void unmap(Slot& slot) {
        if (slot.mapped)
            device_.context().UnmapBuffer(slot.buffer, MAP_READ);
        slot.mapped = nullptr;
    }

    DeviceVk& device_;
    const ComputeStore& buffers_;
    RefCntAutoPtr<IFence> fence_;
    std::vector<Slot> slots_;
    Uint64 signals_ = 0;
};
} // namespace

std::unique_ptr<ReadbackSlots> FullscreenDevice::create_readback(std::size_t bytes,
                                                                 std::size_t slots) {
    auto made = std::make_unique<ReadbackVk>(device_, compute_);
    if (!bytes || !slots || !made->allocate(bytes, slots))
        return nullptr;
    return made;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
