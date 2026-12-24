#pragma once

#include "../Compute.h"
#include "DeviceVk.h"
#include "ImageStore.h"
#include "VulkanGlsl.h"

#include "Buffer.h"
#include "PipelineState.h"
#include "ShaderResourceBinding.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Compute programs and the buffers they share with draws, by OpenGL handle. A
// dispatch obeys the same rules as on OpenGL, so a pass that one backend refuses
// the other refuses as well.
class ComputeStore {
public:
    struct Storage {
        BufferHandle handle;
        Diligent::RefCntAutoPtr<Diligent::IBuffer> buffer;
        BufferUsage usage = BufferUsage::Storage;
        NextUse after = NextUse::None; // What the latest dispatch prepared it for.
    };

    ComputeStore(DeviceVk& device, ImageStore& images);

    // A compiled program that has no layout yet.
    struct Kernel {
        VulkanProgram source;
        Diligent::RefCntAutoPtr<Diligent::IShader> shader;
    };
    // The source has its includes expanded. Empty on failure.
    std::optional<Kernel> compile(std::string_view source, std::string& error);

    // The layout is the one the pass declares.
    bool add_program(ProgramHandle program,
                     const Kernel& kernel,
                     ComputeLayout layout,
                     std::string& error);
    bool add_program(ProgramHandle program,
                     std::string_view source,
                     ComputeLayout layout,
                     std::string& error);
    // Data may be empty, which leaves the contents undefined.
    bool create_buffer(BufferHandle handle,
                       std::size_t bytes,
                       BufferUsage usage,
                       const char* label,
                       std::span<const std::byte> data = {});
    bool update(BufferHandle handle, std::size_t offset, std::span<const std::byte> data);
    // Forgets the handle. Commands already recorded keep the object alive.
    void erase(BufferHandle handle) {
        std::erase_if(buffers_, [&](const Storage& known) { return known.handle == handle; });
    }
    void erase(ProgramHandle handle) {
        std::erase_if(programs_, [&](const Program& known) { return known.handle == handle; });
    }
    const Storage* find(BufferHandle handle) const {
        return lookup(buffers_, handle);
    }

    // Records nothing and explains itself in `refusal` when it returns false.
    bool dispatch(const ComputeDispatch& command, std::string& refusal);

private:
    template<class T>
    using Ref = Diligent::RefCntAutoPtr<T>;
    struct Program {
        ProgramHandle handle;
        VulkanProgram source;
        ComputeLayout layout;
        Ref<Diligent::IPipelineState> pipeline;
        Ref<Diligent::IBuffer> uniforms;
        // An optional parameter that is left out keeps its last value.
        std::vector<std::byte> values;
    };
    // An image the dispatch writes, or reads as storage, at one level.
    struct StorageUse {
        Diligent::ITexture* texture = nullptr;
        std::uint32_t level = 0;
        bool sampled = false; // Another level of it is sampled at the same time.
    };
    struct Plan;

    bool resolve(const ComputeDispatch& command,
                 const Program& program,
                 Plan& plan,
                 std::string& refusal);

    DeviceVk& device_;
    ImageStore& images_;
    std::vector<Program> programs_;
    std::vector<Storage> buffers_;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
