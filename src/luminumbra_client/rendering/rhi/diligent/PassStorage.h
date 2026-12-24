#pragma once

#include "../PassResources.h"
#include "../gl/ResourceTable.h"
#include "ComputeStore.h"
#include "DeviceVk.h"
#include "ImageStore.h"

#include <optional>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// The device that draws keeps the graphics programs, with their pipelines.
class RasterPrograms {
public:
    // Fails when the device cannot do all that the description asks for.
    virtual bool link(ProgramHandle program,
                      const GraphicsProgramDesc& desc,
                      ReflectedLayout& reflection,
                      std::string& error) = 0;
    virtual void unlink(ProgramHandle program) = 0;

protected:
    ~RasterPrograms() = default;
};

// Gives passes their programs, images and buffers on Vulkan. The stores next to it
// keep them, so dispatches and draws find them like any other.
class PassStorage final : public PassResources {
public:
    PassStorage(DeviceVk& device,
                RasterPrograms& raster,
                ComputeStore& compute,
                ImageStore& images);

    ProgramHandle create_graphics(const GraphicsProgramDesc& desc, std::string& error) override;
    void declare(ProgramHandle program, const ExpectedLayout& layout) override;
    const ExpectedLayout* declared(ProgramHandle program) const override;
    ProgramHandle create_compute(std::string_view source, std::string& error) override;
    bool prepare(ProgramHandle program, ComputeLayout layout, std::string& error) override;
    const ReflectedLayout& reflected(ProgramHandle program) override;
    TextureHandle create_image(const ImageDesc& desc, const char* label) override;
    BufferHandle create_buffer(std::size_t bytes,
                               BufferUsage usage,
                               const char* label,
                               const void* data) override;
    bool write(BufferHandle buffer, std::size_t offset, std::span<const std::byte> data) override;
    void clear(BufferHandle buffer) override;
    bool read(BufferHandle buffer, std::span<std::byte> data) override;
    void release(ProgramHandle program) override;
    void release(TextureHandle image) override;
    void release(BufferHandle buffer) override;

private:
    struct Drawing {
        ProgramHandle handle;
        ReflectedLayout reflection;
        std::optional<ExpectedLayout> expected;
    };
    // A compute pipeline needs the layout, which the pass gives later.
    struct Program {
        ProgramHandle handle;
        ReflectedLayout reflection;
        ComputeStore::Kernel kernel;
        bool prepared = false;
    };

    bool made(ProgramHandle program) const override {
        return handles_.find(program) != nullptr;
    }
    bool made(TextureHandle image) const override {
        return handles_.find(image) != nullptr;
    }
    bool made(BufferHandle buffer) const override {
        return handles_.find(buffer) != nullptr;
    }

    DeviceVk& device_;
    RasterPrograms& raster_;
    ComputeStore& compute_;
    ImageStore& images_;
    ResourceTable handles_;
    std::vector<Program> programs_;
    std::vector<Drawing> drawing_;
};

// What the reflection of a linked OpenGL program says about its samplers and blocks.
ReflectedLayout reflect(const VulkanProgram& program);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
