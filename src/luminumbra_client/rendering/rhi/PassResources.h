#pragma once

#include "../ShaderReflection.h"
#include "Compute.h"
#include "Program.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra::Rendering::Rhi {

// The programs, images and buffers that passes own on a device other than OpenGL. The
// owners in Compute.h and Program.h hold only a handle, so they send a new object to the
// device in use, and everything after that to the device that made it. Render thread only.
class PassResources {
public:
    PassResources(const PassResources&) = delete;
    PassResources& operator=(const PassResources&) = delete;

    // Where new objects go. Null means OpenGL. DeviceScope sets it.
    static PassResources* current() {
        return current_;
    }
    static void use(PassResources* resources) {
        current_ = resources;
    }
    // Who made the object. Null means OpenGL, or that its device is gone and took the
    // object along.
    template<class Handle>
    static PassResources* owner(Handle handle) {
        auto* one = first_;
        while (one && !one->made(handle))
            one = one->next_;
        return one;
    }

    // An empty handle means failure, here and below.
    virtual ProgramHandle create_graphics(const GraphicsProgramDesc& desc, std::string& error) = 0;
    // The layout that a pass expects of its graphics program, for draws and reloads.
    virtual void declare(ProgramHandle program, const ExpectedLayout& layout) = 0;
    virtual const ExpectedLayout* declared(ProgramHandle program) const = 0;
    virtual ProgramHandle create_compute(std::string_view source, std::string& error) = 0;
    virtual bool prepare(ProgramHandle program, ComputeLayout layout, std::string& error) = 0;
    virtual const ReflectedLayout& reflected(ProgramHandle program) = 0;

    virtual TextureHandle create_image(const ImageDesc& desc, const char* label) = 0;
    // Null data leaves the contents undefined.
    virtual BufferHandle
    create_buffer(std::size_t bytes, BufferUsage usage, const char* label, const void* data) = 0;
    virtual bool
    write(BufferHandle buffer, std::size_t offset, std::span<const std::byte> data) = 0;
    virtual void clear(BufferHandle buffer) = 0;
    // Waits for the device. Only after a dispatch that named a copy as its next use.
    virtual bool read(BufferHandle buffer, std::span<std::byte> data) = 0;

    virtual void release(ProgramHandle program) = 0;
    virtual void release(TextureHandle image) = 0;
    virtual void release(BufferHandle buffer) = 0;

protected:
    PassResources()
        : next_(std::exchange(first_, this)) {}
    ~PassResources() {
        auto** link = &first_;
        while (*link != this)
            link = &(*link)->next_;
        *link = next_;
        if (current_ == this)
            current_ = nullptr;
    }

private:
    // Only what this object made. Handles it was merely told about belong to others.
    virtual bool made(ProgramHandle program) const = 0;
    virtual bool made(TextureHandle image) const = 0;
    virtual bool made(BufferHandle buffer) const = 0;

    // Without destructors, so owners that outlive every static object can still ask.
    static inline PassResources* first_ = nullptr;
    static inline PassResources* current_ = nullptr;
    PassResources* next_;
};

} // namespace Luminumbra::Rendering::Rhi
