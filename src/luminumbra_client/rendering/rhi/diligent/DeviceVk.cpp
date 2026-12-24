#include "DeviceVk.h"

#include "DebugOutput.h"
#include "EngineFactoryVk.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <mutex>
#include <string_view>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

// Diligent reports through one process-wide function pointer without user data,
// and driver threads may call it.
struct MessageLog {
    std::mutex mutex;
    std::vector<std::string> lines;
    DebugMessageCallbackType previous_callback = nullptr;
    std::atomic<bool> active{false}; // Holds the single device slot.
};
MessageLog& message_log() {
    static MessageLog log;
    return log;
}
std::vector<std::string> logged() {
    auto& log = message_log();
    const std::lock_guard lock(log.mutex);
    return log.lines;
}

// Diligent notes this once while it turns validation on. It speaks of the installed layer's
// age and not of anything we asked Vulkan to do. The layer still runs.
bool layer_age(std::string_view message) {
    return message.starts_with("Layer 'VK_LAYER_KHRONOS_validation' version (") &&
           message.find("is less than the header version") != std::string_view::npos;
}

// Performance advice about a shader output that no attachment takes, and about a vertex
// input that no shader reads. Vulkan defines both: the value is dropped, as OpenGL drops it.
// One program serves targets and meshes of different shapes on purpose. Everything else the
// layer says stays visible.
constexpr std::array<const char*, 2> unused_value_advice{"Undefined-Value-ShaderOutputNotConsumed",
                                                         "WARNING-Shader-OutputNotConsumed"};

void DILIGENT_CALL_TYPE record_message(DEBUG_MESSAGE_SEVERITY severity,
                                       const Char* message,
                                       const Char* function,
                                       const Char* file,
                                       int line) {
    if (severity != DEBUG_MESSAGE_SEVERITY_INFO && message && !layer_age(message)) {
        auto& log = message_log();
        const std::lock_guard lock(log.mutex);
        log.lines.emplace_back(message);
    }
    if (const auto previous = message_log().previous_callback)
        previous(severity, message, function, file, line);
}

// Takes the single device slot and the message hook together.
bool acquire() {
    auto& log = message_log();
    if (log.active.exchange(true))
        return false;
    {
        const std::lock_guard lock(log.mutex);
        log.lines.clear();
    }
    log.previous_callback = DebugMessageCallback;
    SetDebugMessageCallback(record_message);
    return true;
}
void release() {
    auto& log = message_log();
    SetDebugMessageCallback(log.previous_callback);
    log.active = false;
}

bool offered(DEVICE_FEATURE_STATE state) {
    return state != DEVICE_FEATURE_STATE_DISABLED;
}

AdapterFacts facts(const GraphicsAdapterInfo& info) {
    AdapterFacts result;
    result.name = info.Description;
    result.vendor_id = info.VendorId;
    result.device_id = info.DeviceId;
    switch (info.Type) {
        case ADAPTER_TYPE_SOFTWARE:
            result.kind = AdapterKind::Software;
            break;
        case ADAPTER_TYPE_INTEGRATED:
            result.kind = AdapterKind::Integrated;
            break;
        case ADAPTER_TYPE_DISCRETE:
            result.kind = AdapterKind::Discrete;
            break;
        default:
            break;
    }
    result.local_memory_bytes = info.Memory.LocalMemory;
    result.max_texture_2d = info.Texture.MaxTexture2DDimension;
    result.max_texture_3d = info.Texture.MaxTexture3DDimension;
    for (Uint32 i = 0; i < info.NumQueues; ++i)
        result.graphics_queue |=
            (info.Queues[i].QueueType & COMMAND_QUEUE_TYPE_GRAPHICS) == COMMAND_QUEUE_TYPE_GRAPHICS;
    result.compute = offered(info.Features.ComputeShaders);
    result.independent_blend = offered(info.Features.IndependentBlend);
    result.timestamps = offered(info.Features.TimestampQueries);
    result.block_compression = offered(info.Features.TextureCompressionBC);
    result.long_integers = true; // Diligent does not say. The live device does.
    return result;
}

void fail(CapabilitySnapshot& snapshot, DeviceFailure failure, std::string reason) {
    snapshot.failure = failure;
    snapshot.refusals.push_back({"Vulkan device", std::move(reason)});
}
} // namespace

DeviceVk::Creation DeviceVk::create(const DeviceRequest& request) {
    Creation result;
    auto& snapshot = result.snapshot;
    if (!acquire()) {
        fail(snapshot, DeviceFailure::AlreadyActive, "a Vulkan device is already in use");
        return result;
    }
    // The destructor releases the slot, on failure as well.
    std::unique_ptr<DeviceVk> candidate(new DeviceVk);
    const auto finish = [&](bool created) {
        result.messages = logged();
        if (created) {
            candidate->snapshot_ = snapshot;
            result.device = std::move(candidate);
        }
    };

    auto* factory = GetEngineFactoryVk();
    std::vector<AdapterFacts> adapters;
    try {
        const Version minimum{1, 1};
        Uint32 count = 0;
        factory->EnumerateAdapters(minimum, count, nullptr);
        std::vector<GraphicsAdapterInfo> found(count);
        if (count)
            factory->EnumerateAdapters(minimum, count, found.data());
        for (const auto& info : found) {
            adapters.push_back(facts(info));
            adapters.back().id = static_cast<std::uint32_t>(adapters.size() - 1);
        }
    } catch (const std::exception& error) {
        fail(snapshot, DeviceFailure::NoDriver, error.what());
        finish(false);
        return result;
    }
    if (request.amend_adapters)
        request.amend_adapters(adapters);
    if (adapters.empty()) {
        fail(snapshot, DeviceFailure::NoAdapter, "the driver listed no Vulkan 1.1 adapter");
        finish(false);
        return result;
    }
    const auto chosen = choose_adapter(adapters);
    if (!chosen) {
        snapshot.failure = DeviceFailure::MissingRequirement;
        snapshot.adapter = adapters.front();
        for (const auto& adapter : adapters)
            for (auto& refusal : missing_requirements(adapter)) {
                refusal.reason = adapter.name + ": " + refusal.reason;
                snapshot.refusals.push_back(std::move(refusal));
            }
        finish(false);
        return result;
    }
    snapshot.adapter = adapters[*chosen];

    try {
        EngineVkCreateInfo info;
        info.AdapterId = snapshot.adapter.id;
        info.EnableValidation = request.validation;
        info.Features.ComputeShaders = DEVICE_FEATURE_STATE_ENABLED;
        info.Features.IndependentBlend = DEVICE_FEATURE_STATE_ENABLED;
        // Fragment shaders that read gl_PrimitiveID need it.
        info.Features.GeometryShaders = DEVICE_FEATURE_STATE_OPTIONAL;
        // Only for the evidence of where plants put their vertices.
        info.Features.VertexPipelineUAVWritesAndAtomics = DEVICE_FEATURE_STATE_OPTIONAL;
        // Only for the wireframe view.
        info.Features.WireframeFill = DEVICE_FEATURE_STATE_OPTIONAL;
        // Only for LUMIN_HIZ_STATS.
        info.Features.PipelineStatisticsQueries = DEVICE_FEATURE_STATE_OPTIONAL;
        info.IgnoreDebugMessageCount = static_cast<Uint32>(unused_value_advice.size());
        info.ppIgnoreDebugMessageNames = unused_value_advice.data();
        info.Features.TimestampQueries = snapshot.adapter.timestamps
                                             ? DEVICE_FEATURE_STATE_OPTIONAL
                                             : DEVICE_FEATURE_STATE_DISABLED;
        info.Features.TextureCompressionBC = snapshot.adapter.block_compression
                                                 ? DEVICE_FEATURE_STATE_OPTIONAL
                                                 : DEVICE_FEATURE_STATE_DISABLED;
        factory->CreateDeviceAndContextsVk(info, &candidate->device_, &candidate->context_);
    } catch (const std::exception& error) {
        fail(snapshot, DeviceFailure::CreationFailed, error.what());
        finish(false);
        return result;
    }
    if (!candidate->device_ || !candidate->context_) {
        const auto lines = logged();
        fail(snapshot,
             DeviceFailure::CreationFailed,
             lines.empty() ? "the driver gave no reason" : lines.back());
        finish(false);
        return result;
    }

    // Report what the live device enabled, not what enumeration promised.
    const auto& live = candidate->device_->GetDeviceInfo();
    snapshot.effective = Backend::Vulkan;
    snapshot.api_major = live.APIVersion.Major;
    snapshot.api_minor = live.APIVersion.Minor;
    snapshot.adapter.timestamps = live.Features.TimestampQueries == DEVICE_FEATURE_STATE_ENABLED;
    snapshot.adapter.block_compression =
        live.Features.TextureCompressionBC == DEVICE_FEATURE_STATE_ENABLED;
    candidate->read_driver_facts(snapshot.adapter);
    snapshot.refusals = missing_options(snapshot.adapter);
    snapshot.validation = request.validation;
    if (request.validation)
        for (const auto& line : logged())
            if (line.find("Validation layer") != std::string::npos &&
                line.find("is not available") != std::string::npos) {
                snapshot.validation = false;
                snapshot.refusals.push_back({"validation", line});
            }
    finish(true);
    return result;
}

DeviceVk::~DeviceVk() {
    // Diligent reports an error if a context dies with unsubmitted work. This is safe on a
    // lost device too: Vulkan has every wait return in finite time once the device is lost.
    if (context_) {
        context_->Flush();
        context_->WaitForIdle();
    }
    context_.Release();
    device_.Release();
    release();
}

std::vector<std::string> DeviceVk::messages() const {
    return logged();
}

std::vector<std::string> DeviceVk::recorded() {
    return logged();
}

std::vector<std::string> DeviceVk::recorded(std::size_t skip) {
    auto& log = message_log();
    const std::lock_guard lock(log.mutex);
    if (skip >= log.lines.size())
        return {};
    return {log.lines.begin() + static_cast<std::ptrdiff_t>(skip), log.lines.end()};
}

RefCntAutoPtr<ITexture> DeviceVk::create_target(const char* name,
                                                std::uint32_t width,
                                                std::uint32_t height,
                                                TEXTURE_FORMAT format) {
    TextureDesc desc;
    desc.Name = name;
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.BindFlags = BIND_RENDER_TARGET | BIND_SHADER_RESOURCE;
    RefCntAutoPtr<ITexture> texture;
    device_->CreateTexture(desc, nullptr, &texture);
    return texture;
}

std::vector<std::byte> DeviceVk::read(ITexture& texture,
                                      std::size_t texel_bytes,
                                      std::uint32_t level,
                                      std::uint32_t layer) {
    if (!loss_.empty())
        return {};
    auto desc = texture.GetDesc();
    const bool volume = desc.Type == RESOURCE_DIM_TEX_3D;
    if (level >= desc.MipLevels || layer >= (volume ? 1u : desc.ArraySize))
        return {};
    desc.Name = "Readback";
    desc.Type = volume ? RESOURCE_DIM_TEX_3D : RESOURCE_DIM_TEX_2D;
    desc.Width = std::max(desc.Width >> level, 1u);
    desc.Height = std::max(desc.Height >> level, 1u);
    if (volume)
        desc.Depth = std::max(desc.Depth >> level, 1u);
    else
        desc.ArraySize = 1;
    desc.MipLevels = 1;
    desc.Usage = USAGE_STAGING;
    desc.BindFlags = BIND_NONE;
    desc.CPUAccessFlags = CPU_ACCESS_READ;
    desc.MiscFlags = MISC_TEXTURE_FLAG_NONE;
    const std::size_t row = desc.Width * texel_bytes;
    const std::size_t rows = desc.Height;
    const std::size_t slices = volume ? desc.Depth : 1;
    RefCntAutoPtr<ITexture> staging;
    device_->CreateTexture(desc, nullptr, &staging);
    if (!staging)
        return {};
    // A copy may not run inside a render pass.
    context_->SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    CopyTextureAttribs copy;
    copy.pSrcTexture = &texture;
    copy.SrcMipLevel = level;
    copy.SrcSlice = layer;
    copy.pDstTexture = staging;
    copy.SrcTextureTransitionMode = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    copy.DstTextureTransitionMode = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    context_->CopyTexture(copy);
    context_->WaitForIdle();
    MappedTextureSubresource mapped;
    context_->MapTextureSubresource(staging, 0, 0, MAP_READ, MAP_FLAG_DO_NOT_WAIT, nullptr, mapped);
    if (!mapped.pData)
        return {};
    std::vector<std::byte> pixels(row * rows * slices);
    for (std::size_t z = 0; z < slices; ++z)
        for (std::size_t y = 0; y < rows; ++y)
            std::memcpy(pixels.data() + (z * rows + y) * row,
                        static_cast<const std::byte*>(mapped.pData) + z * mapped.DepthStride +
                            y * mapped.Stride,
                        row);
    context_->UnmapTextureSubresource(staging, 0, 0);
    return pixels;
}

std::vector<std::byte> DeviceVk::read(IBuffer& buffer) {
    if (!loss_.empty())
        return {};
    BufferDesc desc;
    desc.Name = "Readback";
    desc.Size = buffer.GetDesc().Size;
    desc.Usage = USAGE_STAGING;
    desc.CPUAccessFlags = CPU_ACCESS_READ;
    RefCntAutoPtr<IBuffer> staging;
    device_->CreateBuffer(desc, nullptr, &staging);
    if (!staging)
        return {};
    context_->SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    context_->CopyBuffer(&buffer, 0, transition, staging, 0, desc.Size, transition);
    context_->WaitForIdle();
    void* mapped = nullptr;
    context_->MapBuffer(staging, MAP_READ, MAP_FLAG_DO_NOT_WAIT, mapped);
    if (!mapped)
        return {};
    std::vector<std::byte> bytes(static_cast<std::size_t>(desc.Size));
    std::memcpy(bytes.data(), mapped, bytes.size());
    context_->UnmapBuffer(staging, MAP_READ);
    return bytes;
}

void DeviceVk::finish() {
    if (!loss_.empty())
        return;
    context_->Flush();
    if (!working())
        return;
    context_->WaitForIdle();
    context_->FinishFrame();
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
