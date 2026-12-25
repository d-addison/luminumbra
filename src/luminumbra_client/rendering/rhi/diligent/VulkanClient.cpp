#include "../ClientBackend.h"

#include "../gl/CallGuard.h"
#include "FullscreenDevice.h"
#include "Window.h"

#include "core/Log.h"
#include "luminumbra_common/core/Environment.h"

#include <GLFW/glfw3.h>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
using namespace DiligentBackend;

bool wants_validation() {
    // The same switch that asks the OpenGL driver to report mistakes.
    const auto flag = Core::ReadEnvironment("LUMIN_GL_DEBUG");
    return flag && !flag->empty() && *flag != "0";
}

// To test what the client does then. Zero never loses it.
int frames_until_loss() {
    const auto frames = Core::ReadEnvironment("LUMIN_RHI_LOSE_AFTER");
    return frames ? std::atoi(frames->c_str()) : 0;
}

// Makes a developer build as strict as a packaged one.
bool requires_modules() {
    const auto mode = Core::ReadEnvironment("LUMIN_VULKAN_MODULES");
    return mode && *mode == "require";
}

class VulkanClient final : public ClientBackend {
public:
    ~VulkanClient() override {
        if (current_ == this)
            current_ = nullptr;
        if (device_) {
            const auto& shaders = device_->shaders();
            LUMINUMBRA_CORE_INFO("Vulkan shaders: {} from the module file, {} compiled in play",
                                 shaders.from_modules,
                                 shaders.compiled_here);
            measure_memory();
            if (peak_memory_.budget_bytes > 0)
                LUMINUMBRA_CORE_INFO("{}", memory_report(peak_memory_));
        }
        scope_.reset();
        window_.reset();
        draws_.reset();
        device_.reset();
        report();
    }

    bool open(GLFWwindow& window, std::string& error, const VulkanOptions& options) {
        Diligent::NativeWindow native;
        if (!native_window(window, native)) {
            error = "Vulkan needs a window of X11 or Windows, and this one is neither";
            return false;
        }
        auto made = DeviceVk::create({.validation = wants_validation(), .amend_adapters = {}});
        if (!made.device) {
            error = "no Vulkan device: " + std::string(failure_name(made.snapshot.failure));
            for (const auto& refusal : made.snapshot.refusals)
                error += "; " + refusal.feature + ": " + refusal.reason;
            return false;
        }
        device_ = std::move(made.device);
        LUMINUMBRA_CORE_INFO("{}", capability_report(device_->snapshot()));
        if (!supply_shaders(options, error))
            return false;
        int width = 0, height = 0;
        glfwGetFramebufferSize(&window, &width, &height);
        window_ = Window::open(
            *device_,
            native,
            {static_cast<u32>(width > 0 ? width : 0), static_cast<u32>(height > 0 ? height : 0)},
            error);
        if (!window_)
            return false;
        draws_ = std::make_unique<FullscreenDevice>(*device_);
        if (!draws_->bind_window(window_->canvas(), true)) {
            error = "the depth image of the window could not be made";
            return false;
        }
        // Nothing may reach OpenGL from here on: there is no context.
        if (!Gl::CallGuard::install()) {
            error = "the guard against OpenGL calls could not be installed";
            return false;
        }
        scope_.emplace(*draws_);
        current_ = this;
        return true;
    }

    AdapterIdentity identity() const override {
        const auto& snapshot = device_->snapshot();
        AdapterIdentity result;
        result.inputs.vendor = vendor_name(snapshot.adapter.vendor_id);
        result.inputs.renderer = snapshot.adapter.name;
        result.inputs.version = "Vulkan " + std::to_string(snapshot.api_major) + "." +
                                std::to_string(snapshot.api_minor);
        // Shared memory says nothing about what a graphics card has to itself.
        if (snapshot.adapter.kind == AdapterKind::Discrete && snapshot.adapter.local_memory_bytes)
            result.inputs.dedicatedVideoMemoryBytes = snapshot.adapter.local_memory_bytes;
        return result;
    }

    bool resize(Extent extent) override {
        const auto* before = &window_->canvas();
        const auto& desc = before->GetDesc();
        const bool same = extent.width == desc.Width && extent.height == desc.Height;
        if (same && !window_->minimized())
            return true;
        if (!window_->resize(extent))
            return false;
        return &window_->canvas() == before || draws_->bind_window(window_->canvas(), true);
    }

    void clear(std::array<float, 4> color) override {
        draws_->clear_window(color);
    }

    bool present(bool wait_for_display) override {
        const bool shown = window_->present(wait_for_display);
        if (lose_after_ > 0) {
            --lose_after_;
            if (lose_after_ == 0)
                device_->lose("LUMIN_RHI_LOSE_AFTER asked for it");
        }
        report();
        if (++frames_ % 64 == 0)
            measure_memory();
        if (!device_->loss().empty() && !reported_loss_) {
            reported_loss_ = true;
            LUMINUMBRA_CORE_ERROR("The Vulkan device is lost: {}", device_->loss());
        }
        return shown;
    }

    std::string loss() const override {
        return device_->loss();
    }

private:
    bool supply_shaders(const VulkanOptions& options, std::string& error) {
        const bool require = options.require_modules || requires_modules();
        if (options.modules.empty() && !require)
            return true;
        auto& shaders = device_->shaders();
        std::string reason;
        auto modules = ShaderModules::load(options.modules, reason);
        if (modules) {
            shaders.modules = std::move(*modules);
        } else if (require) {
            error = "the compiled shaders cannot be used: " + reason;
            return false;
        } else {
            LUMINUMBRA_CORE_WARN("[Vulkan] {} cannot be used: {}. Every shader is compiled now.",
                                 module_file_name,
                                 reason);
        }
        shaders.policy = require ? ModulePolicy::Require : ModulePolicy::Prefer;
        return true;
    }

    void measure_memory() {
        const auto use = device_->memory_use();
        if (use && use->used_bytes >= peak_memory_.used_bytes)
            peak_memory_ = *use;
    }

    // What Diligent and the validation layer said since the last time.
    void report() {
        for (const auto& line : DeviceVk::recorded(reported_)) {
            LUMINUMBRA_CORE_WARN("[Vulkan] {}", line);
            ++reported_;
        }
    }

    std::unique_ptr<DeviceVk> device_;
    std::unique_ptr<FullscreenDevice> draws_;
    std::unique_ptr<Window> window_;
    std::optional<DeviceScope> scope_;
    std::size_t reported_ = 0;
    bool reported_loss_ = false;
    std::uint64_t frames_ = 0;
    MemoryUse peak_memory_;
    int lose_after_ = frames_until_loss();
};
} // namespace

std::unique_ptr<ClientBackend>
open_vulkan_client(GLFWwindow& window, std::string& error, const VulkanOptions& options) {
    auto client = std::make_unique<VulkanClient>();
    if (!client->open(window, error, options))
        return nullptr;
    return client;
}

} // namespace Luminumbra::Rendering::Rhi
