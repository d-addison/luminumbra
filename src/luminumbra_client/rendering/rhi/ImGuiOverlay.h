#pragma once

#include "../RenderResourceRegistry.h"
#include "Program.h"

#include <cstdint>
#include <vector>

struct ImDrawData;
struct ImDrawList;
struct ImTextureData;

namespace Luminumbra::Rendering::Rhi {
class ResourceTable;
class UiBackend;

// Draws Dear ImGui to the window through the device in use. OpenGL has the backend that comes
// with ImGui. Render thread only.
class ImGuiOverlay {
public:
    ImGuiOverlay(const ImGuiOverlay&) = delete;
    ImGuiOverlay& operator=(const ImGuiOverlay&) = delete;

    // Null while OpenGL draws ImGui.
    static ImGuiOverlay* current() {
        return current_;
    }
    // Needs an ImGui context and a device with a UI. False if its program does not compile.
    static bool start();
    static void stop();

    void new_frame();
    void render(ImDrawData& data);
    // What ImGui may use for an image of someone else until the next frame. An image that is
    // gone by the time it is drawn is left out.
    std::uint64_t borrow(TextureHandle image);

private:
    ImGuiOverlay();
    ~ImGuiOverlay();

    void update(ImTextureData& texture);
    void release(ImTextureData& texture);
    void draw(const ImDrawData& data, const ImDrawList& list);
    [[nodiscard]] TextureHandle image(std::uint64_t id) const;

    inline static ImGuiOverlay* current_ = nullptr;
    UiBackend& backend_;
    std::unique_ptr<ResourceTable> handles_;
    RenderResourceRegistry resources_; // Commands name one. It holds nothing.
    Program program_;
    std::vector<TextureHandle> own_;
    std::vector<TextureHandle> borrowed_;
};

} // namespace Luminumbra::Rendering::Rhi
